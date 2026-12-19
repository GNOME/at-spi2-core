/*
 * AT-SPI - Assistive Technology Service Provider Interface
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

/*
 * Applications that registered before a client asks for the desktop for the
 * first time must still have the desktop as the cached parent of their root.
 *
 * The client has an event listener that makes a synchronous call, as
 * screen readers do.  Two applications start before the client's first
 * atspi_get_desktop (): the first one has sent Cache.Ready, the second one's
 * registration makes the registry send children-changed.  libatspi used to
 * process both signals while it read the list of applications, before it
 * knew the registry's unique name, and the synchronous call in the listener
 * then went to the first application after libatspi had asked it for its
 * cache items.
 */

#include "atspi/atspi.h"
#include <gio/gio.h>
#include <glib.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

/* Readiness probes: short calls, bounded by an overall deadline */
#define CALL_TIMEOUT_MS 200
#define STARTUP_TIMEOUT_US (10 * G_USEC_PER_SEC)
#define CACHE_TIMEOUT_US (5 * G_USEC_PER_SEC)

typedef struct
{
  GPid pid;
  gchar *name;
  gchar *unique_name;
} TestApp;

static AtspiAccessible *first_root;
static AtspiEventListener *listener;
static TestApp apps[2];
static guint synchronous_calls;

static gchar *
get_accessibility_bus_address (void)
{
  g_autoptr (GDBusConnection) session_bus = NULL;
  g_autoptr (GVariant) reply = NULL;
  g_autoptr (GError) error = NULL;
  const gchar *address;

  session_bus = g_bus_get_sync (G_BUS_TYPE_SESSION, NULL, &error);
  if (!session_bus)
    g_error ("Failed to connect to session bus: %s", error->message);

  reply = g_dbus_connection_call_sync (session_bus,
                                       "org.a11y.Bus",
                                       "/org/a11y/bus",
                                       "org.a11y.Bus",
                                       "GetAddress",
                                       NULL,
                                       G_VARIANT_TYPE ("(s)"),
                                       G_DBUS_CALL_FLAGS_NONE,
                                       -1,
                                       NULL,
                                       &error);
  if (!reply)
    g_error ("Failed to get accessibility bus address: %s", error->message);

  g_variant_get (reply, "(&s)", &address);
  return g_strdup (address);
}

static gboolean
cache_is_ready (GDBusConnection *bus, const gchar *owner)
{
  g_autoptr (GVariant) reply = NULL;

  /* The bridge registers its cache object and sends Cache.Ready together */
  reply = g_dbus_connection_call_sync (bus,
                                       owner,
                                       "/org/a11y/atspi/cache",
                                       "org.a11y.atspi.Cache",
                                       "GetItems",
                                       NULL,
                                       NULL,
                                       G_DBUS_CALL_FLAGS_NONE,
                                       CALL_TIMEOUT_MS,
                                       NULL,
                                       NULL);
  return reply != NULL;
}

static gboolean
start_application (GDBusConnection *bus, TestApp *app, guint index)
{
  g_autoptr (GError) error = NULL;
  gint64 deadline = g_get_monotonic_time () + STARTUP_TIMEOUT_US;
  gchar *argv[] = {
    TESTS_BUILD_DIR "/app-test",
    "--test-data-file",
    TESTS_DATA_DIR "/test-application.xml",
    "--atspi-dbus-name",
    NULL,
    NULL,
  };

  /* Unique per run, so that a helper left from an earlier run does not match */
  app->name = g_strdup_printf ("org.a11y.atspi.test.DesktopParent%u_%d", index, (int) getpid ());
  argv[4] = app->name;
  if (!g_spawn_async (NULL, argv, NULL, G_SPAWN_DO_NOT_REAP_CHILD,
                      NULL, NULL, &app->pid, &error))
    {
      g_test_message ("Failed to start test application: %s", error->message);
      return FALSE;
    }

  while (g_get_monotonic_time () < deadline)
    {
      g_autoptr (GVariant) reply = NULL;

      reply = g_dbus_connection_call_sync (bus,
                                           "org.freedesktop.DBus",
                                           "/org/freedesktop/DBus",
                                           "org.freedesktop.DBus",
                                           "GetNameOwner",
                                           g_variant_new ("(s)", app->name),
                                           G_VARIANT_TYPE ("(s)"),
                                           G_DBUS_CALL_FLAGS_NONE,
                                           CALL_TIMEOUT_MS,
                                           NULL,
                                           NULL);
      if (reply)
        {
          const gchar *owner;

          g_variant_get (reply, "(&s)", &owner);
          if (cache_is_ready (bus, owner))
            {
              app->unique_name = g_strdup (owner);
              return TRUE;
            }
        }

      g_usleep (10 * 1000);
    }

  g_test_message ("Test application %s did not register", app->name);
  return FALSE;
}

static void
stop_application (TestApp *app)
{
  if (app->pid)
    {
      kill (app->pid, SIGTERM);
      waitpid (app->pid, NULL, 0);
      g_spawn_close_pid (app->pid);
      app->pid = 0;
    }
  g_clear_pointer (&app->name, g_free);
  g_clear_pointer (&app->unique_name, g_free);
}

static gboolean
is_test_application (AtspiAccessible *accessible)
{
  const gchar *bus_name = accessible->parent.app->bus_name;

  return !g_strcmp0 (bus_name, apps[0].unique_name) ||
         !g_strcmp0 (bus_name, apps[1].unique_name);
}

static void
on_event (AtspiEvent *event, void *data)
{
  if (G_VALUE_HOLDS (&event->any_data, ATSPI_TYPE_ACCESSIBLE))
    {
      AtspiAccessible *accessible = g_value_get_object (&event->any_data);

      if (!first_root && accessible &&
          !g_strcmp0 (accessible->parent.app->bus_name, apps[0].unique_name))
        first_root = g_object_ref (accessible);
    }

  /* A synchronous call to the first application while the event is delivered */
  if (first_root)
    {
      GArray *relations = atspi_accessible_get_relation_set (first_root, NULL);
      if (relations)
        g_array_free (relations, TRUE);
      synchronous_calls++;
    }
  g_boxed_free (ATSPI_TYPE_EVENT, event);
}

typedef struct
{
  AtspiAccessible *desktop;
  gint64 deadline;
} CheckData;

static gboolean
check_parents (gpointer user_data)
{
  CheckData *data = user_data;
  GPtrArray *children = data->desktop->children;
  guint i, found = 0, cached = 0;

  /* Read the cached parents directly: atspi_accessible_get_parent () would
   * ask the application if no parent were cached. */
  for (i = 0; i < children->len; i++)
    {
      AtspiAccessible *child = g_ptr_array_index (children, i);

      if (!child || !is_test_application (child))
        continue;
      found++;
      if (child->cached_properties & ATSPI_CACHE_PARENT)
        cached++;
    }

  if ((found < 2 || cached < found) && g_get_monotonic_time () < data->deadline)
    return G_SOURCE_CONTINUE;

  g_assert_cmpuint (synchronous_calls, >, 0);
  g_assert_cmpuint (found, ==, 2);
  for (i = 0; i < children->len; i++)
    {
      AtspiAccessible *child = g_ptr_array_index (children, i);

      if (!child || !is_test_application (child))
        continue;
      g_assert_true (child->cached_properties & ATSPI_CACHE_PARENT);
      g_assert_true (child->accessible_parent == data->desktop);
    }

  atspi_event_quit ();
  return G_SOURCE_REMOVE;
}

static void
test_desktop_is_parent_of_early_applications (void)
{
  g_autofree gchar *address = NULL;
  g_autoptr (GDBusConnection) bus = NULL;
  g_autoptr (GError) error = NULL;
  CheckData data;

  g_assert_cmpint (atspi_init (), ==, 0);
  listener = atspi_event_listener_new (on_event, NULL, NULL);
  g_assert_true (atspi_event_listener_register (listener, "object:children-changed", NULL));

  /* A separate connection, so that the client's own messages stay queued */
  address = get_accessibility_bus_address ();
  bus = g_dbus_connection_new_for_address_sync (
      address,
      G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
          G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION,
      NULL,
      NULL,
      &error);
  g_assert_no_error (error);

  if (bus && start_application (bus, &apps[0], 1) && start_application (bus, &apps[1], 2))
    {
      data.desktop = atspi_get_desktop (0);
      data.deadline = g_get_monotonic_time () + CACHE_TIMEOUT_US;
      g_timeout_add (10, check_parents, &data);
      atspi_event_main ();
      g_object_unref (data.desktop);
    }
  else
    g_test_fail ();

  g_clear_object (&first_root);
  /* The listener is not unreferenced: after deregistering, libatspi still
   * holds a 56-byte allocation that only the listener keeps reachable, and
   * LeakSanitizer in the asan-build job would report it. */
  atspi_event_listener_deregister (listener, "object:children-changed", NULL);
  stop_application (&apps[1]);
  stop_application (&apps[0]);
  g_assert_cmpint (atspi_exit (), ==, 0);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_set_nonfatal_assertions ();
  g_test_add_func ("/atspi/desktop-is-parent-of-early-applications",
                   test_desktop_is_parent_of_early_applications);
  return g_test_run ();
}
