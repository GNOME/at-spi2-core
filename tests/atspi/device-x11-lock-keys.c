/*
 * AT-SPI - Assistive Technology Service Provider Interface
 *
 * Copyright 2026 Emanuel Helms
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

/* An AtspiDeviceX11 turns off the lock action of Caps Lock while the key is
 * mapped as a modifier.  The test starts an Xvfb server of its own, so that
 * it never changes the keyboards of the session it runs in, and presses
 * keys there with XTEST. */

#include "atspi/atspi-device-x11.h"
#include "atspi/atspi.h"

#include <X11/XKBlib.h>
#include <X11/Xatom.h>
#include <X11/extensions/XInput2.h>
#include <X11/extensions/XTest.h>
#include <X11/keysym.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define TIMEOUT_USEC (5 * G_USEC_PER_SEC)

static GPid xvfb_pid;
static const gchar *test_program;
static Display *display;
static gint caps_keycode;
static gint insert_keycode;
static Atom lock_keys;

static void
free_keyboard (gpointer xkb)
{
  XkbFreeKeyboard (xkb, 0, True);
}

/* Returns the compatibility maps of the keyboards */
static GPtrArray *
get_keyboards (void)
{
  GPtrArray *keyboards = g_ptr_array_new_with_free_func (free_keyboard);
  XIDeviceInfo *devices;
  gint n_devices = 0;
  gint i, j;

  devices = XIQueryDevice (display, XIAllDevices, &n_devices);
  for (i = 0; i < n_devices; i++)
    for (j = 0; j < devices[i].num_classes; j++)
      if (devices[i].classes[j]->type == XIKeyClass)
        {
          XkbDescPtr xkb = XkbGetMap (display, 0, devices[i].deviceid);

          g_assert_nonnull (xkb);
          g_assert_cmpint (XkbGetCompatMap (display, XkbSymInterpMask, xkb), ==, Success);
          g_ptr_array_add (keyboards, xkb);
          break;
        }
  XIFreeDeviceInfo (devices);
  return keyboards;
}

/* Returns whether every keyboard has a Caps_Lock interpretation and each
 * of them has an action of the type with the modifiers */
static gboolean
caps_lock_actions_are (guchar type, guchar mods)
{
  GPtrArray *keyboards = get_keyboards ();
  gboolean result = keyboards->len > 0;
  guint i;
  gint j;

  for (i = 0; i < keyboards->len; i++)
    {
      XkbDescPtr xkb = g_ptr_array_index (keyboards, i);
      gboolean found = FALSE;

      for (j = 0; j < xkb->compat->num_si; j++)
        {
          XkbSymInterpretPtr interpret = &xkb->compat->sym_interpret[j];
          XkbAction *action = (XkbAction *) &interpret->act;

          if (interpret->sym != XK_Caps_Lock)
            continue;
          found = TRUE;
          result &= action->type == type && action->mods.mask == mods &&
                    action->mods.real_mods == mods;
        }
      result &= found;
    }
  g_ptr_array_unref (keyboards);
  return result;
}

static gboolean
all_locking (void)
{
  return caps_lock_actions_are (XkbSA_LockMods, LockMask);
}

static gboolean
all_turned_off (void)
{
  return caps_lock_actions_are (XkbSA_NoAction, LockMask);
}

/* Changes the Caps Lock action of every keyboard, the way another client
 * would */
static void
set_caps_lock_actions (guchar type, guchar mask)
{
  GPtrArray *keyboards = get_keyboards ();
  guint i;
  gint j;

  for (i = 0; i < keyboards->len; i++)
    {
      XkbDescPtr xkb = g_ptr_array_index (keyboards, i);

      for (j = 0; j < xkb->compat->num_si; j++)
        {
          XkbSymInterpretPtr interpret = &xkb->compat->sym_interpret[j];
          XkbAction *action = (XkbAction *) &interpret->act;

          if (interpret->sym != XK_Caps_Lock)
            continue;
          action->type = type;
          action->mods.mask = mask;
          action->mods.real_mods = mask;
        }
      g_assert_true (XkbSetCompatMap (display, XkbSymInterpMask, xkb, True));
    }
  g_ptr_array_unref (keyboards);
  XSync (display, False);
}

static gint
count_keyboards (void)
{
  GPtrArray *keyboards = get_keyboards ();
  gint n = keyboards->len;

  g_ptr_array_unref (keyboards);
  return n;
}

static gboolean
caps_lock_is_locked (void)
{
  XkbStateRec state = { 0 };

  XkbGetState (display, XkbUseCoreKbd, &state);
  return (state.locked_mods & LockMask) != 0;
}

static void
set_caps_lock_locked (gboolean locked)
{
  XkbLockModifiers (display, XkbUseCoreKbd, LockMask, locked ? LockMask : 0);
  XSync (display, False);
}

static void
tap_key (gint keycode)
{
  XTestFakeKeyEvent (display, keycode, True, CurrentTime);
  XTestFakeKeyEvent (display, keycode, False, CurrentTime);
  XSync (display, False);
}

/* Returns whether a single press of Caps Lock locks it, and unlocks it */
static gboolean
caps_lock_locks (void)
{
  gboolean locked;

  g_assert_false (caps_lock_is_locked ());
  tap_key (caps_keycode);
  locked = caps_lock_is_locked ();
  set_caps_lock_locked (FALSE);
  return locked;
}

/* Runs the main loop until the condition is met, so that the devices
 * handle the events of their display connections */
static gboolean
iterate_until (gboolean (*condition) (void))
{
  gint64 end = g_get_monotonic_time () + TIMEOUT_USEC;

  while (g_get_monotonic_time () < end)
    {
      while (g_get_monotonic_time () < end && g_main_context_iteration (NULL, FALSE))
        ;
      if (condition ())
        return TRUE;
      g_usleep (10 * 1000);
    }
  return condition ();
}

static gint64 quiet_time;

static gboolean
is_quiet (void)
{
  return g_get_monotonic_time () >= quiet_time && !g_main_context_pending (NULL);
}

/* Lets the devices handle the notifications of their own changes, so that
 * a test of another client's change depends on the notifications of that
 * change */
static void
settle (void)
{
  XSync (display, False);
  quiet_time = g_get_monotonic_time () + G_USEC_PER_SEC / 5;
  g_assert_true (iterate_until (is_quiet));
}

/* Returns the number of records of devices on the root window */
static gint
count_records (void)
{
  Atom type = None;
  int format = 0;
  unsigned long n = 0, after;
  unsigned char *data = NULL;

  XGetWindowProperty (display, DefaultRootWindow (display), lock_keys, 0, 1024, False,
                      XA_CARDINAL, &type, &format, &n, &after, &data);
  if (data)
    XFree (data);
  return n / 3;
}

static void
check_restored (void)
{
  g_assert_true (all_locking ());
  g_assert_true (caps_lock_locks ());
  g_assert_cmpint (count_records (), ==, 0);
}

/* Mapping turns the action off, and one unmap or finalizing turns it on */
static void
test_map_and_unmap (void)
{
  AtspiDevice *device = ATSPI_DEVICE (atspi_device_x11_new ());
  guint modifier;

  check_restored ();
  modifier = atspi_device_map_modifier (device, caps_keycode);
  g_assert_cmpuint (modifier, !=, 0);
  g_assert_cmpuint (atspi_device_map_modifier (device, caps_keycode), ==, modifier);
  g_assert_true (all_turned_off ());
  g_assert_false (caps_lock_locks ());

  atspi_device_unmap_modifier (device, caps_keycode);
  check_restored ();
  atspi_device_unmap_modifier (device, caps_keycode);
  check_restored ();

  g_assert_cmpuint (atspi_device_map_keysym_modifier (device, XK_Caps_Lock), !=, 0);
  g_assert_true (all_turned_off ());
  g_object_unref (device);
  check_restored ();
}

/* Only a mapped key with the Caps_Lock keysym turns the action off */
static void
test_two_keys (void)
{
  AtspiDevice *device = ATSPI_DEVICE (atspi_device_x11_new ());

  g_assert_cmpuint (atspi_device_map_modifier (device, insert_keycode), !=, 0);
  check_restored ();
  atspi_device_map_modifier (device, caps_keycode);
  g_assert_true (all_turned_off ());

  atspi_device_unmap_modifier (device, insert_keycode);
  g_assert_true (all_turned_off ());
  g_assert_false (caps_lock_locks ());

  atspi_device_unmap_modifier (device, caps_keycode);
  check_restored ();
  g_object_unref (device);
}

/* A modifier that is locked already stays locked */
static void
test_locked_stays_locked (void)
{
  AtspiDevice *device = ATSPI_DEVICE (atspi_device_x11_new ());

  set_caps_lock_locked (TRUE);
  atspi_device_map_modifier (device, caps_keycode);
  g_assert_true (caps_lock_is_locked ());
  tap_key (caps_keycode);
  g_assert_true (caps_lock_is_locked ());
  g_assert_cmpuint (atspi_device_get_locked_modifiers (device) & LockMask, ==, LockMask);

  set_caps_lock_locked (FALSE);
  atspi_device_unmap_modifier (device, caps_keycode);
  g_object_unref (device);
  check_restored ();
}

/* The action is turned off again after another client loads a keymap, as
 * setxkbmap does */
static void
test_reloaded_keymap (void)
{
  AtspiDevice *device = ATSPI_DEVICE (atspi_device_x11_new ());
  XkbComponentNamesRec names = { NULL, "evdev", "complete", "complete", "pc+us", NULL };
  XkbDescPtr xkb;

  atspi_device_map_modifier (device, caps_keycode);
  settle ();
  g_assert_true (all_turned_off ());
  xkb = XkbGetKeyboardByName (display, XkbUseCoreKbd, &names, XkbGBN_AllComponentsMask,
                              XkbGBN_AllComponentsMask, True);
  g_assert_nonnull (xkb);
  XkbFreeKeyboard (xkb, 0, True);
  g_assert_cmpint (XKeysymToKeycode (display, XK_Caps_Lock), ==, caps_keycode);
  g_assert_true (iterate_until (all_turned_off));
  g_assert_false (caps_lock_locks ());

  g_object_unref (device);
  check_restored ();
}

/* A saved keymap loaded again loses the modifiers of the turned off action */
static void
test_saved_keymap (void)
{
  AtspiDevice *device = ATSPI_DEVICE (atspi_device_x11_new ());

  atspi_device_map_modifier (device, caps_keycode);
  settle ();
  g_assert_true (all_turned_off ());
  set_caps_lock_actions (XkbSA_NoAction, 0);
  g_assert_true (iterate_until (all_turned_off));
  g_assert_false (caps_lock_locks ());

  /* Also just before the key is unmapped */
  set_caps_lock_actions (XkbSA_NoAction, 0);
  atspi_device_unmap_modifier (device, caps_keycode);
  check_restored ();
  g_object_unref (device);
}

static void
set_keysym (gint keycode, KeySym *keysyms, gint n)
{
  XChangeKeyboardMapping (display, keycode, n, keysyms, 1);
  XSync (display, False);
}

/* The action follows another client changing the keysym of a mapped key */
static void
test_changed_keysym (void)
{
  AtspiDevice *device = ATSPI_DEVICE (atspi_device_x11_new ());
  KeySym caps_lock = XK_Caps_Lock;
  KeySym *keysyms;
  gint n;

  keysyms = XGetKeyboardMapping (display, insert_keycode, 1, &n);
  atspi_device_map_modifier (device, insert_keycode);
  settle ();
  set_keysym (insert_keycode, &caps_lock, 1);
  g_assert_true (iterate_until (all_turned_off));
  g_assert_false (caps_lock_locks ());

  set_keysym (insert_keycode, keysyms, n);
  XFree (keysyms);
  g_assert_true (iterate_until (all_locking));
  atspi_device_unmap_modifier (device, insert_keycode);
  g_object_unref (device);
  check_restored ();
}

static gint added_keyboards;

static gboolean
added_keyboards_turned_off (void)
{
  return count_keyboards () == added_keyboards && all_turned_off ();
}

static void
change_master (gboolean add)
{
  XIAnyHierarchyChangeInfo change = { 0 };
  XIDeviceInfo *devices;
  gint n_devices = 0;
  gint i;

  if (add)
    {
      change.add.type = XIAddMaster;
      change.add.name = "lock keys test";
      change.add.send_core = True;
      change.add.enable = True;
      g_assert_cmpint (XIChangeHierarchy (display, &change, 1), ==, Success);
      XSync (display, False);
      return;
    }

  devices = XIQueryDevice (display, XIAllMasterDevices, &n_devices);
  for (i = 0; i < n_devices; i++)
    if (devices[i].use == XIMasterKeyboard && g_str_equal (devices[i].name, "lock keys test keyboard"))
      {
        change.remove.type = XIRemoveMaster;
        change.remove.deviceid = devices[i].deviceid;
        change.remove.return_mode = XIFloating;
        g_assert_cmpint (XIChangeHierarchy (display, &change, 1), ==, Success);
      }
  XIFreeDeviceInfo (devices);
  XSync (display, False);
}

/* The action is turned off on the keyboards of a new master device */
static void
test_added_keyboard (void)
{
  AtspiDevice *device = ATSPI_DEVICE (atspi_device_x11_new ());
  gint keyboards = count_keyboards ();

  atspi_device_map_modifier (device, caps_keycode);
  settle ();
  g_assert_true (all_turned_off ());
  change_master (TRUE);
  added_keyboards = keyboards + 2;
  g_assert_true (iterate_until (added_keyboards_turned_off));

  atspi_device_unmap_modifier (device, caps_keycode);
  g_assert_cmpint (count_keyboards (), ==, keyboards + 2);
  g_assert_true (all_locking ());
  change_master (FALSE);
  g_object_unref (device);
  check_restored ();
}

static int
ignore_bad_window (Display *dpy, XErrorEvent *event)
{
  g_assert_cmpint (event->error_code, ==, BadWindow);
  return 0;
}

/* Returns the number of windows of live devices.  A window of a killed
 * process may be destroyed while it is counted. */
static gint
count_device_windows (void)
{
  int (*handler) (Display *, XErrorEvent *) = XSetErrorHandler (ignore_bad_window);
  Window root, parent, *children = NULL;
  unsigned int n = 0, i;
  gint count = 0;

  XQueryTree (display, DefaultRootWindow (display), &root, &parent, &children, &n);
  for (i = 0; i < n; i++)
    {
      Atom type = None;
      int format;
      unsigned long items, after;
      unsigned char *data = NULL;

      XGetWindowProperty (display, children[i], lock_keys, 0, 1, False, XA_CARDINAL, &type,
                          &format, &items, &after, &data);
      if (data)
        XFree (data);
      count += type == XA_CARDINAL;
    }
  if (children)
    XFree (children);
  XSync (display, False);
  XSetErrorHandler (handler);
  return count;
}

/* An action that another client turned off is never turned on */
static void
test_foreign_action_kept (void)
{
  AtspiDevice *device = ATSPI_DEVICE (atspi_device_x11_new ());

  /* Without modifiers, also after that client removed the records */
  set_caps_lock_actions (XkbSA_NoAction, 0);
  atspi_device_map_modifier (device, caps_keycode);
  settle ();
  XDeleteProperty (display, DefaultRootWindow (display), lock_keys);
  XSync (display, False);
  atspi_device_unmap_modifier (device, caps_keycode);
  g_object_unref (device);
  device = ATSPI_DEVICE (atspi_device_x11_new ());
  g_object_unref (device);
  g_assert_true (caps_lock_actions_are (XkbSA_NoAction, 0));

  /* With modifiers, as a compiled keymap can have it */
  set_caps_lock_actions (XkbSA_NoAction, LockMask);
  device = ATSPI_DEVICE (atspi_device_x11_new ());
  atspi_device_map_modifier (device, caps_keycode);
  atspi_device_unmap_modifier (device, caps_keycode);
  g_object_unref (device);
  g_assert_true (all_turned_off ());

  set_caps_lock_actions (XkbSA_LockMods, LockMask);
  check_restored ();
}

/* Devices share the action, and one takes it over from a finalized one */
static void
test_two_devices (void)
{
  AtspiDevice *first = ATSPI_DEVICE (atspi_device_x11_new ());
  AtspiDevice *second;

  atspi_device_map_modifier (first, caps_keycode);
  g_assert_true (all_turned_off ());

  second = ATSPI_DEVICE (atspi_device_x11_new ());
  g_assert_true (all_turned_off ());
  atspi_device_map_modifier (second, caps_keycode);
  g_assert_cmpint (count_records (), ==, 2);
  atspi_device_unmap_modifier (second, caps_keycode);
  g_assert_true (all_turned_off ());
  g_object_unref (second);
  g_assert_true (all_turned_off ());
  g_assert_false (caps_lock_locks ());
  g_assert_cmpint (count_records (), ==, 1);

  atspi_device_map_modifier (first, insert_keycode);
  second = ATSPI_DEVICE (atspi_device_x11_new ());
  atspi_device_map_modifier (second, caps_keycode);
  g_object_unref (first);
  g_assert_true (all_turned_off ());
  g_assert_false (caps_lock_locks ());

  g_object_unref (second);
  check_restored ();
}

static gint mapping_process_in;

/* Starts a process that maps Caps Lock and is killed without finalizing
 * its device */
static GPid
start_mapping_process (void)
{
  const gchar *argv[] = { test_program, "--map-caps-lock", NULL };
  gchar buffer[8] = { 0 };
  GError *error = NULL;
  GPid pid;
  gint out;

  /* The process also ends when this one does, as on a failed assertion */
  g_spawn_async_with_pipes (NULL, (gchar **) argv, NULL, G_SPAWN_DO_NOT_REAP_CHILD, NULL, NULL,
                            &pid, &mapping_process_in, &out, NULL, &error);
  g_assert_no_error (error);
  g_assert_cmpint (read (out, buffer, sizeof (buffer) - 1), >, 0);
  g_assert_cmpstr (buffer, ==, "ready\n");
  close (out);
  return pid;
}

static void
kill_process (GPid pid)
{
  gint64 end = g_get_monotonic_time () + TIMEOUT_USEC;

  kill (pid, SIGKILL);
  waitpid (pid, NULL, 0);
  g_spawn_close_pid (pid);
  close (mapping_process_in);
  /* The server destroys the window of the process when its connection is
   * closed */
  while (count_device_windows () > 0 && g_get_monotonic_time () < end)
    g_usleep (10 * 1000);
  g_assert_cmpint (count_device_windows (), ==, 0);
}

/* A new device turns on the action that a killed process left turned off */
static void
test_killed_process (void)
{
  GPid pid = start_mapping_process ();
  AtspiDevice *device;

  g_assert_true (all_turned_off ());
  kill_process (pid);
  g_assert_true (all_turned_off ());
  g_assert_cmpint (count_records (), ==, 1);
  device = ATSPI_DEVICE (atspi_device_x11_new ());
  check_restored ();
  g_object_unref (device);
}

/* Stops Xvfb also when an assertion fails or the test is terminated */
static void
stop_xvfb_and_raise (int sig)
{
  kill (xvfb_pid, SIGTERM);
  signal (sig, SIG_DFL);
  raise (sig);
}

static gboolean
start_xvfb (void)
{
  gchar *xvfb = g_find_program_in_path ("Xvfb");
  gint out;
  gchar buffer[32] = { 0 };
  gchar *display_name;
  gssize len = 0;
  gssize n;
  GError *error = NULL;

  if (!xvfb)
    return FALSE;

  {
    /* Xvfb also exits when the last client disconnects, should this
     * process be killed */
    const gchar *argv[] = { xvfb, "-displayfd", "1", "-nolisten", "tcp", "-terminate", NULL };

    g_spawn_async_with_pipes (NULL, (gchar **) argv, NULL, G_SPAWN_DO_NOT_REAP_CHILD | G_SPAWN_STDERR_TO_DEV_NULL,
                              NULL, NULL, &xvfb_pid, NULL, &out, NULL, &error);
  }
  g_free (xvfb);
  g_assert_no_error (error);
  signal (SIGABRT, stop_xvfb_and_raise);
  signal (SIGTERM, stop_xvfb_and_raise);

  /* Xvfb writes the display number once it accepts connections */
  while (len < (gssize) sizeof (buffer) - 1 && !strchr (buffer, '\n') &&
         (n = read (out, buffer + len, sizeof (buffer) - 1 - len)) > 0)
    len += n;
  close (out);
  g_assert_nonnull (strchr (buffer, '\n'));

  display_name = g_strdup_printf (":%d", atoi (buffer));
  g_setenv ("DISPLAY", display_name, TRUE);
  g_free (display_name);
  return TRUE;
}

static void
stop_xvfb (void)
{
  kill (xvfb_pid, SIGTERM);
  waitpid (xvfb_pid, NULL, 0);
  g_spawn_close_pid (xvfb_pid);
}

int
main (int argc, char **argv)
{
  int event, error, major = 2, minor = 0;
  int ret;

  /* The process of start_mapping_process () */
  if (argc == 2 && g_str_equal (argv[1], "--map-caps-lock"))
    {
      AtspiDevice *device;
      gchar c;

      atspi_init ();
      device = ATSPI_DEVICE (atspi_device_x11_new ());
      atspi_device_map_keysym_modifier (device, XK_Caps_Lock);
      g_print ("ready\n");
      while (read (STDIN_FILENO, &c, 1) > 0)
        ;
      return 1;
    }

  test_program = argv[0];
  g_test_init (&argc, &argv, NULL);

  if (!start_xvfb ())
    {
      g_print ("1..0 # SKIP Xvfb is not installed\n");
      return 77;
    }

  display = XOpenDisplay (NULL);
  g_assert_nonnull (display);
  g_assert_true (XkbQueryExtension (display, NULL, &event, &error, NULL, NULL));
  g_assert_true (XTestQueryExtension (display, &event, &error, &major, &minor));
  major = 2;
  minor = 0;
  g_assert_cmpint (XIQueryVersion (display, &major, &minor), ==, Success);

  caps_keycode = XKeysymToKeycode (display, XK_Caps_Lock);
  insert_keycode = XKeysymToKeycode (display, XK_Insert);
  g_assert_cmpint (caps_keycode, !=, 0);
  g_assert_cmpint (insert_keycode, !=, 0);
  g_assert_true (all_locking ());
  lock_keys = XInternAtom (display, "_AT_SPI_LOCK_KEYS", False);

  atspi_init ();

  g_test_add_func ("/device-x11/lock-keys/map-and-unmap", test_map_and_unmap);
  g_test_add_func ("/device-x11/lock-keys/two-keys", test_two_keys);
  g_test_add_func ("/device-x11/lock-keys/locked-stays-locked", test_locked_stays_locked);
  g_test_add_func ("/device-x11/lock-keys/reloaded-keymap", test_reloaded_keymap);
  g_test_add_func ("/device-x11/lock-keys/saved-keymap", test_saved_keymap);
  g_test_add_func ("/device-x11/lock-keys/changed-keysym", test_changed_keysym);
  g_test_add_func ("/device-x11/lock-keys/added-keyboard", test_added_keyboard);
  g_test_add_func ("/device-x11/lock-keys/foreign-action-kept", test_foreign_action_kept);
  g_test_add_func ("/device-x11/lock-keys/two-devices", test_two_devices);
  g_test_add_func ("/device-x11/lock-keys/killed-process", test_killed_process);

  ret = g_test_run ();

  XCloseDisplay (display);
  stop_xvfb ();
  return ret;
}
