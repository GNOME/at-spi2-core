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

typedef struct
{
  guint id;
  gint calls;
} Grab;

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
  g_object_unref (device);
}

static guint
add_grab (AtspiDevice *device, AtspiKeyCallback callback, Grab *grab)
{
  AtspiKeyDefinition kd = { 0 };

  kd.keycode = KEYCODE;
  kd.modifiers = MODIFIERS;
  grab->id = atspi_device_add_key_grab (device, &kd, callback, grab, NULL);
  g_assert_cmpuint (grab->id, !=, 0);
  return grab->id;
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
  g_assert_cmpint (second.calls, ==, 1);
}

static void
test_watcher_unrefs_device (void)
{
  AtspiDevice *device = g_object_new (ATSPI_TYPE_DEVICE, NULL);
  Grab watcher = { 0 }, grab = { 0 };

  g_object_add_weak_pointer (G_OBJECT (device), (gpointer *) &device);
  atspi_device_add_key_watcher (device, unref_device_callback, &watcher, NULL);
  add_grab (device, count_callback, &grab);

  g_assert_true (atspi_device_notify_key (device, TRUE, KEYCODE, 0, MODIFIERS, ""));
  g_assert_null (device);
  g_assert_cmpint (watcher.calls, ==, 1);
  g_assert_cmpint (grab.calls, ==, 1);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);

  g_test_add_func ("/device/grab-unrefs-device", test_grab_unrefs_device);
  g_test_add_func ("/device/watcher-unrefs-device", test_watcher_unrefs_device);

  return g_test_run ();
}
