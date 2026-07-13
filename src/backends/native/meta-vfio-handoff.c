/*
 * Copyright (C) 2026 Austen (vfio-handoff fork)
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License as
 * published by the Free Software Foundation; either version 2 of the
 * License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, see <http://www.gnu.org/licenses/>.
 *
 */

/*
 * MetaVfioHandoff exposes a small private session-bus interface that lets a
 * trusted helper (e.g. a libvirt hook) hand a secondary GPU to a virtual
 * machine at runtime and take it back afterwards:
 *
 *   org.gnome.Mutter.VfioHandoff  at  /org/gnome/Mutter/VfioHandoff
 *     SuspendGPU(s device_path)  -- remove the GPU and close its fds
 *     ResumeGPU(s device_path)   -- re-add the GPU
 *
 * The caller must disable the GPU's output first (via the DisplayConfig API)
 * before calling SuspendGPU, and re-enable it after ResumeGPU. This lives on
 * the user's session bus, so it is only reachable by the user's own session.
 */

#include "config.h"

#include "backends/native/meta-vfio-handoff.h"

#include <gio/gio.h>

#include "backends/native/meta-backend-native-private.h"
#include "backends/native/meta-dp2-delegate.h"

#define META_VFIO_HANDOFF_BUS_NAME "org.gnome.Mutter.VfioHandoff"
#define META_VFIO_HANDOFF_OBJECT_PATH "/org/gnome/Mutter/VfioHandoff"

struct _MetaVfioHandoff
{
  GObject parent;

  MetaBackendNative *backend_native; /* not owned; the backend owns us */

  guint name_id;
  guint registration_id;
  GDBusConnection *connection;
};

G_DEFINE_FINAL_TYPE (MetaVfioHandoff, meta_vfio_handoff, G_TYPE_OBJECT)

static const char introspection_xml[] =
  "<node>"
  "  <interface name='org.gnome.Mutter.VfioHandoff'>"
  "    <method name='SuspendGPU'>"
  "      <arg type='s' name='device_path' direction='in'/>"
  "    </method>"
  "    <method name='ResumeGPU'>"
  "      <arg type='s' name='device_path' direction='in'/>"
  "    </method>"
  "    <method name='StartDelegate'>"
  "      <arg type='s' name='device_path' direction='in'/>"
  "      <arg type='s' name='connector' direction='in'/>"
  "    </method>"
  "    <method name='StopDelegate'>"
  "    </method>"
  "  </interface>"
  "</node>";

static GDBusNodeInfo *node_info = NULL;

static void
handle_method_call (GDBusConnection       *connection,
                    const char            *sender,
                    const char            *object_path,
                    const char            *interface_name,
                    const char            *method_name,
                    GVariant              *parameters,
                    GDBusMethodInvocation *invocation,
                    gpointer               user_data)
{
  MetaVfioHandoff *handoff = META_VFIO_HANDOFF (user_data);
  g_autoptr (GError) error = NULL;
  gboolean ok;

  if (g_strcmp0 (method_name, "SuspendGPU") == 0)
    {
      const char *device_path = NULL;

      g_variant_get (parameters, "(&s)", &device_path);
      g_message ("VfioHandoff: SuspendGPU('%s')", device_path);
      ok = meta_backend_native_suspend_gpu (handoff->backend_native,
                                            device_path, &error);
    }
  else if (g_strcmp0 (method_name, "ResumeGPU") == 0)
    {
      const char *device_path = NULL;

      g_variant_get (parameters, "(&s)", &device_path);
      g_message ("VfioHandoff: ResumeGPU('%s')", device_path);
      ok = meta_backend_native_resume_gpu (handoff->backend_native,
                                           device_path, &error);
    }
  else if (g_strcmp0 (method_name, "StartDelegate") == 0)
    {
      const char *device_path = NULL;
      const char *connector = NULL;
      MetaDp2Delegate *delegate =
        meta_backend_native_get_dp2_delegate (handoff->backend_native);

      g_variant_get (parameters, "(&s&s)", &device_path, &connector);
      g_message ("VfioHandoff: StartDelegate('%s','%s')", device_path, connector);
      if (!delegate)
        {
          g_dbus_method_invocation_return_error (invocation, G_DBUS_ERROR,
                                                 G_DBUS_ERROR_NOT_SUPPORTED,
                                                 "Delegated output not available");
          return;
        }
      ok = meta_dp2_delegate_start (delegate, device_path, connector, &error);
    }
  else if (g_strcmp0 (method_name, "StopDelegate") == 0)
    {
      MetaDp2Delegate *delegate =
        meta_backend_native_get_dp2_delegate (handoff->backend_native);

      g_message ("VfioHandoff: StopDelegate");
      if (!delegate)
        {
          g_dbus_method_invocation_return_error (invocation, G_DBUS_ERROR,
                                                 G_DBUS_ERROR_NOT_SUPPORTED,
                                                 "Delegated output not available");
          return;
        }
      ok = meta_dp2_delegate_stop (delegate, &error);
    }
  else
    {
      g_dbus_method_invocation_return_error (invocation,
                                             G_DBUS_ERROR,
                                             G_DBUS_ERROR_UNKNOWN_METHOD,
                                             "Unknown method %s", method_name);
      return;
    }

  if (ok)
    g_dbus_method_invocation_return_value (invocation, NULL);
  else
    g_dbus_method_invocation_return_gerror (invocation, error);
}

static const GDBusInterfaceVTable interface_vtable = {
  handle_method_call,
  NULL,
  NULL,
};

static void
on_bus_acquired (GDBusConnection *connection,
                 const char      *name,
                 gpointer         user_data)
{
  MetaVfioHandoff *handoff = META_VFIO_HANDOFF (user_data);
  g_autoptr (GError) error = NULL;

  g_set_object (&handoff->connection, connection);
  handoff->registration_id =
    g_dbus_connection_register_object (connection,
                                       META_VFIO_HANDOFF_OBJECT_PATH,
                                       node_info->interfaces[0],
                                       &interface_vtable,
                                       handoff, NULL,
                                       &error);
  if (handoff->registration_id == 0)
    {
      g_warning ("VfioHandoff: failed to export object on '%s': %s",
                 META_VFIO_HANDOFF_OBJECT_PATH, error->message);
    }
  else
    {
      g_message ("VfioHandoff: acquired '%s', exported '%s'",
                 name, META_VFIO_HANDOFF_OBJECT_PATH);
    }
}

static void
on_name_lost (GDBusConnection *connection,
              const char      *name,
              gpointer         user_data)
{
  g_warning ("VfioHandoff: lost or could not acquire D-Bus name '%s'", name);
}

MetaVfioHandoff *
meta_vfio_handoff_new (MetaBackendNative *backend_native)
{
  MetaVfioHandoff *handoff;

  handoff = g_object_new (META_TYPE_VFIO_HANDOFF, NULL);
  handoff->backend_native = backend_native;
  handoff->name_id = g_bus_own_name (G_BUS_TYPE_SESSION,
                                     META_VFIO_HANDOFF_BUS_NAME,
                                     G_BUS_NAME_OWNER_FLAGS_NONE,
                                     on_bus_acquired, NULL, on_name_lost,
                                     handoff, NULL);
  return handoff;
}

static void
meta_vfio_handoff_dispose (GObject *object)
{
  MetaVfioHandoff *handoff = META_VFIO_HANDOFF (object);

  if (handoff->registration_id != 0 && handoff->connection)
    {
      g_dbus_connection_unregister_object (handoff->connection,
                                           handoff->registration_id);
      handoff->registration_id = 0;
    }
  g_clear_handle_id (&handoff->name_id, g_bus_unown_name);
  g_clear_object (&handoff->connection);

  G_OBJECT_CLASS (meta_vfio_handoff_parent_class)->dispose (object);
}

static void
meta_vfio_handoff_class_init (MetaVfioHandoffClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  object_class->dispose = meta_vfio_handoff_dispose;

  if (node_info == NULL)
    node_info = g_dbus_node_info_new_for_xml (introspection_xml, NULL);
}

static void
meta_vfio_handoff_init (MetaVfioHandoff *handoff)
{
}
