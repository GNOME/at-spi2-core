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

/* Callbacks of key grabs and device listeners that change the device, its
 * grabs or the listener's callbacks while they run. These tests use the base
 * AtspiDevice, which needs no windowing system, and call the listener's
 * dispatch directly. */

#include "atspi/atspi-device.h"
#include "atspi/atspi.h"

#define KEYCODE 58
#define MODIFIERS (1 << ATSPI_MODIFIER_CONTROL)

/* A device on which every key grab fails */
typedef struct
{
  AtspiDevice parent;
} TestFailingDevice;

typedef struct
{
  AtspiDeviceClass parent_class;
} TestFailingDeviceClass;

G_DEFINE_TYPE (TestFailingDevice, test_failing_device, ATSPI_TYPE_DEVICE)

static gboolean
test_failing_device_add_key_grab (AtspiDevice *device, AtspiKeyDefinition *kd)
{
  return FALSE;
}

static void
test_failing_device_init (TestFailingDevice *device)
{
}

static void
test_failing_device_class_init (TestFailingDeviceClass *klass)
{
  AtspiDeviceClass *device_class = (AtspiDeviceClass *) klass;

  device_class->add_key_grab = test_failing_device_add_key_grab;
}

typedef struct _Grab Grab;
struct _Grab
{
  guint id;
  gint calls;
  gint destroyed;
  Grab *other;
  AtspiDevice *device;
  guint added_id;
};

/* Every Grab passed to the device as user data */
static GPtrArray *known_grabs;

/* Set while a callback changes the device or its grabs */
static gboolean in_callback;

static void
grab_destroyed (gpointer data)
{
  Grab *grab;

  /* The argument must be the user data; check it before using it */
  g_assert_true (g_ptr_array_find (known_grabs, data, NULL));
  grab = data;
  g_assert_false (in_callback);
  grab->destroyed++;
}

static void
count_callback (AtspiDevice *device, gboolean pressed, guint keycode, guint keysym, guint modifiers, const gchar *keystring, void *user_data)
{
  Grab *grab = user_data;

  grab->calls++;
}

static void
use_device_callback (AtspiDevice *device, gboolean pressed, guint keycode, guint keysym, guint modifiers, const gchar *keystring, void *user_data)
{
  Grab *grab = user_data;

  grab->calls++;
  g_assert_null (atspi_device_get_app_id (device));
}

static void
unref_device_callback (AtspiDevice *device, gboolean pressed, guint keycode, guint keysym, guint modifiers, const gchar *keystring, void *user_data)
{
  Grab *grab = user_data;

  grab->calls++;
  in_callback = TRUE;
  g_object_unref (device);
  in_callback = FALSE;
}

static void
remove_self_callback (AtspiDevice *device, gboolean pressed, guint keycode, guint keysym, guint modifiers, const gchar *keystring, void *user_data)
{
  Grab *grab = user_data;

  grab->calls++;
  in_callback = TRUE;
  atspi_device_remove_key_grab (device, grab->id);
  in_callback = FALSE;
}

static void
remove_other_callback (AtspiDevice *device, gboolean pressed, guint keycode, guint keysym, guint modifiers, const gchar *keystring, void *user_data)
{
  Grab *grab = user_data;

  grab->calls++;
  if (grab->other->id)
    {
      in_callback = TRUE;
      atspi_device_remove_key_grab (device, grab->other->id);
      in_callback = FALSE;
      grab->other->id = 0;
    }
}

static guint
add_grab (AtspiDevice *device, AtspiKeyCallback callback, Grab *grab)
{
  AtspiKeyDefinition kd = { 0 };

  kd.keycode = KEYCODE;
  kd.modifiers = MODIFIERS;
  g_ptr_array_add (known_grabs, grab);
  grab->id = atspi_device_add_key_grab (device, &kd, callback, grab, grab_destroyed);
  g_assert_cmpuint (grab->id, !=, 0);
  return grab->id;
}

static void
add_watcher (AtspiDevice *device, AtspiKeyCallback callback, Grab *watcher)
{
  g_ptr_array_add (known_grabs, watcher);
  atspi_device_add_key_watcher (device, callback, watcher, grab_destroyed);
}

static void
add_other_callback (AtspiDevice *device, gboolean pressed, guint keycode, guint keysym, guint modifiers, const gchar *keystring, void *user_data)
{
  Grab *grab = user_data;

  grab->calls++;
  if (!grab->other->id)
    add_grab (device, count_callback, grab->other);
}

static void
test_grab_unrefs_device (void)
{
  AtspiDevice *device = g_object_new (ATSPI_TYPE_DEVICE, NULL);
  Grab first = { 0 }, second = { 0 };

  g_object_add_weak_pointer (G_OBJECT (device), (gpointer *) &device);
  add_grab (device, unref_device_callback, &first);
  add_grab (device, use_device_callback, &second);

  /* The callback drops the last reference; the device stays alive until
   * the event has been dispatched */
  g_assert_true (atspi_device_notify_key (device, TRUE, KEYCODE, 0, MODIFIERS, ""));
  g_assert_null (device);
  g_assert_cmpint (first.calls, ==, 1);
  g_assert_cmpint (first.destroyed, ==, 1);
  g_assert_cmpint (second.calls, ==, 1);
  g_assert_cmpint (second.destroyed, ==, 1);
}

static void
test_watcher_unrefs_device (void)
{
  AtspiDevice *device = g_object_new (ATSPI_TYPE_DEVICE, NULL);
  Grab watcher = { 0 }, grab = { 0 };

  g_object_add_weak_pointer (G_OBJECT (device), (gpointer *) &device);
  add_watcher (device, unref_device_callback, &watcher);
  add_grab (device, count_callback, &grab);

  /* The destroy notify of the watcher must not run while it does */
  g_assert_true (atspi_device_notify_key (device, TRUE, KEYCODE, 0, MODIFIERS, ""));
  g_assert_null (device);
  g_assert_cmpint (watcher.calls, ==, 1);
  g_assert_cmpint (watcher.destroyed, ==, 1);
  g_assert_cmpint (grab.calls, ==, 1);
  g_assert_cmpint (grab.destroyed, ==, 1);
}

static void
test_grab_removes_itself (void)
{
  AtspiDevice *device = g_object_new (ATSPI_TYPE_DEVICE, NULL);
  Grab first = { 0 }, second = { 0 };

  add_grab (device, remove_self_callback, &first);
  add_grab (device, count_callback, &second);

  g_assert_true (atspi_device_notify_key (device, TRUE, KEYCODE, 0, MODIFIERS, ""));
  g_assert_cmpint (first.calls, ==, 1);
  g_assert_cmpint (first.destroyed, ==, 1);
  g_assert_cmpint (second.calls, ==, 1);

  g_assert_true (atspi_device_notify_key (device, TRUE, KEYCODE, 0, MODIFIERS, ""));
  g_assert_cmpint (first.calls, ==, 1);
  g_assert_cmpint (first.destroyed, ==, 1);
  g_assert_cmpint (second.calls, ==, 2);

  atspi_device_remove_key_grab (device, second.id);
  g_assert_cmpint (second.destroyed, ==, 1);
  g_object_unref (device);
}

static void
test_grab_removes_later_grab (void)
{
  AtspiDevice *device = g_object_new (ATSPI_TYPE_DEVICE, NULL);
  Grab first = { 0 }, second = { 0 };

  first.other = &second;
  add_grab (device, remove_other_callback, &first);
  add_grab (device, count_callback, &second);

  /* The second grab is removed before its turn and is not called. Its
   * destroy notify runs once, after the dispatch. */
  g_assert_true (atspi_device_notify_key (device, TRUE, KEYCODE, 0, MODIFIERS, ""));
  g_assert_cmpint (first.calls, ==, 1);
  g_assert_cmpint (second.calls, ==, 0);
  g_assert_cmpint (second.destroyed, ==, 1);

  g_assert_true (atspi_device_notify_key (device, TRUE, KEYCODE, 0, MODIFIERS, ""));
  g_assert_cmpint (first.calls, ==, 2);
  g_assert_cmpint (second.calls, ==, 0);
  g_assert_cmpint (second.destroyed, ==, 1);

  g_object_unref (device);
  g_assert_cmpint (first.destroyed, ==, 1);
  g_assert_cmpint (second.destroyed, ==, 1);
}

static void
test_grab_adds_grab (void)
{
  AtspiDevice *device = g_object_new (ATSPI_TYPE_DEVICE, NULL);
  Grab first = { 0 }, second = { 0 };

  first.other = &second;
  add_grab (device, add_other_callback, &first);

  /* A grab added during the dispatch is called from the next event on */
  g_assert_true (atspi_device_notify_key (device, TRUE, KEYCODE, 0, MODIFIERS, ""));
  g_assert_cmpuint (second.id, !=, 0);
  g_assert_cmpint (second.calls, ==, 0);

  g_assert_true (atspi_device_notify_key (device, TRUE, KEYCODE, 0, MODIFIERS, ""));
  g_assert_cmpint (first.calls, ==, 2);
  g_assert_cmpint (second.calls, ==, 1);

  g_object_unref (device);
}

static void
test_destroy_on_finalize (void)
{
  AtspiDevice *device = g_object_new (ATSPI_TYPE_DEVICE, NULL);
  Grab grab = { 0 }, watcher = { 0 };

  add_grab (device, count_callback, &grab);
  add_watcher (device, count_callback, &watcher);
  g_object_unref (device);
  g_assert_cmpint (grab.destroyed, ==, 1);
  g_assert_cmpint (watcher.destroyed, ==, 1);
}

/* At finalize, removes the other grab and tries to add a grab and a key
 * watcher to the device that is being finalized */
static void
change_device_destroyed (gpointer data)
{
  Grab *grab = data;
  AtspiKeyDefinition kd = { 0 };

  grab_destroyed (data);
  kd.keycode = KEYCODE;
  kd.modifiers = MODIFIERS;
  atspi_device_remove_key_grab (grab->device, grab->other->id);
  grab->added_id = atspi_device_add_key_grab (grab->device, &kd, count_callback, grab->other, grab_destroyed);
  atspi_device_add_key_watcher (grab->device, count_callback, grab->other, grab_destroyed);
}

static void
test_destroy_changes_device_at_finalize (void)
{
  AtspiDevice *device = g_object_new (ATSPI_TYPE_DEVICE, NULL);
  AtspiKeyDefinition kd = { 0 };
  Grab first = { 0 }, second = { 0 };

  kd.keycode = KEYCODE;
  kd.modifiers = MODIFIERS;
  first.other = &second;
  first.device = device;
  g_ptr_array_add (known_grabs, &first);
  first.id = atspi_device_add_key_grab (device, &kd, count_callback, &first, change_device_destroyed);
  add_grab (device, count_callback, &second);

  /* Removing the second grab at finalize does nothing; it is released
   * with the device. The grab and the key watcher added at finalize, both
   * with the second grab's user data, are refused, and their destroy
   * notifies run at once. */
  g_object_unref (device);
  g_assert_cmpint (first.destroyed, ==, 1);
  g_assert_cmpuint (first.added_id, ==, 0);
  g_assert_cmpint (second.destroyed, ==, 3);
}

static void
test_destroy_on_failed_grab (void)
{
  AtspiDevice *device = g_object_new (test_failing_device_get_type (), NULL);
  AtspiKeyDefinition kd = { 0 };
  Grab grab = { 0 };

  kd.keycode = KEYCODE;
  kd.modifiers = MODIFIERS;
  g_ptr_array_add (known_grabs, &grab);
  g_assert_cmpuint (atspi_device_add_key_grab (device, &kd, count_callback, &grab, grab_destroyed), ==, 0);
  g_assert_cmpint (grab.destroyed, ==, 1);
  g_object_unref (device);
  g_assert_cmpint (grab.destroyed, ==, 1);
}

typedef struct
{
  AtspiDeviceListener *listener;
  gint self_calls;
  gint other_calls;
  gint added_calls;
  gboolean changed;
} ListenerData;

static void
dispatch (AtspiDeviceListener *listener)
{
  AtspiDeviceEvent event = { 0 };

  event.type = ATSPI_KEY_PRESSED_EVENT;
  event.event_string = (gchar *) "";
  ATSPI_DEVICE_LISTENER_GET_CLASS (listener)->device_event (listener, &event);
}

static gboolean
other_callback (AtspiDeviceEvent *event, void *user_data)
{
  ListenerData *data = user_data;

  data->other_calls++;
  g_boxed_free (ATSPI_TYPE_DEVICE_EVENT, event);
  return FALSE;
}

static gboolean
added_callback (AtspiDeviceEvent *event, void *user_data)
{
  ListenerData *data = user_data;

  data->added_calls++;
  g_boxed_free (ATSPI_TYPE_DEVICE_EVENT, event);
  return FALSE;
}

static gboolean
remove_self_listener_callback (AtspiDeviceEvent *event, void *user_data)
{
  ListenerData *data = user_data;

  data->self_calls++;
  atspi_device_listener_remove_callback (data->listener, remove_self_listener_callback);
  g_boxed_free (ATSPI_TYPE_DEVICE_EVENT, event);
  return FALSE;
}

static gboolean
change_callbacks_callback (AtspiDeviceEvent *event, void *user_data)
{
  ListenerData *data = user_data;

  data->self_calls++;
  if (!data->changed)
    {
      atspi_device_listener_remove_callback (data->listener, other_callback);
      atspi_device_listener_add_callback (data->listener, added_callback, NULL, data);
      data->changed = TRUE;
    }
  g_boxed_free (ATSPI_TYPE_DEVICE_EVENT, event);
  return FALSE;
}

static void
test_listener_callback_removes_itself (void)
{
  ListenerData data = { 0 };

  data.listener = atspi_device_listener_new (other_callback, &data, NULL);
  /* Callbacks that are added later run first */
  atspi_device_listener_add_callback (data.listener, remove_self_listener_callback, NULL, &data);

  dispatch (data.listener);
  g_assert_cmpint (data.self_calls, ==, 1);
  g_assert_cmpint (data.other_calls, ==, 1);

  dispatch (data.listener);
  g_assert_cmpint (data.self_calls, ==, 1);
  g_assert_cmpint (data.other_calls, ==, 2);
  g_object_unref (data.listener);
}

static void
test_listener_callback_changes_callbacks (void)
{
  ListenerData data = { 0 };

  data.listener = atspi_device_listener_new (other_callback, &data, NULL);
  atspi_device_listener_add_callback (data.listener, change_callbacks_callback, NULL, &data);

  /* The removed callback is not called, and the added one only from the
   * next event on */
  dispatch (data.listener);
  g_assert_cmpint (data.self_calls, ==, 1);
  g_assert_cmpint (data.other_calls, ==, 0);
  g_assert_cmpint (data.added_calls, ==, 0);

  dispatch (data.listener);
  g_assert_cmpint (data.self_calls, ==, 2);
  g_assert_cmpint (data.other_calls, ==, 0);
  g_assert_cmpint (data.added_calls, ==, 1);
  g_object_unref (data.listener);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  known_grabs = g_ptr_array_new ();

  g_test_add_func ("/device/grab-unrefs-device", test_grab_unrefs_device);
  g_test_add_func ("/device/watcher-unrefs-device", test_watcher_unrefs_device);
  g_test_add_func ("/device/grab-removes-itself", test_grab_removes_itself);
  g_test_add_func ("/device/grab-removes-later-grab", test_grab_removes_later_grab);
  g_test_add_func ("/device/grab-adds-grab", test_grab_adds_grab);
  g_test_add_func ("/device/destroy-on-finalize", test_destroy_on_finalize);
  g_test_add_func ("/device/destroy-on-failed-grab", test_destroy_on_failed_grab);
  g_test_add_func ("/device/destroy-changes-device-at-finalize", test_destroy_changes_device_at_finalize);
  g_test_add_func ("/device-listener/callback-removes-itself", test_listener_callback_removes_itself);
  g_test_add_func ("/device-listener/callback-changes-callbacks", test_listener_callback_changes_callbacks);

  return g_test_run ();
}
