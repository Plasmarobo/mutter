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

#include "config.h"

#include <errno.h>
#include <execinfo.h>
#include <fcntl.h>
#include <gio/gio.h>
#include <glib/gstdio.h>
#include <signal.h>
#include <string.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include "backends/meta-backend-private.h"
#include "backends/meta-monitor-config-manager.h"
#include "backends/meta-monitor-manager-private.h"
#include "backends/native/meta-backend-native.h"
#include "backends/native/meta-backend-native-private.h"
#include "backends/native/meta-dp2-delegate.h"
#include "backends/native/meta-gpu-kms.h"
#include "backends/native/meta-kms.h"
#include "backends/native/meta-kms-connector.h"
#include "backends/native/meta-kms-device.h"
#include "backends/native/meta-renderer-native.h"
#include "backends/native/meta-renderer-native-private.h"
#include "backends/native/meta-vfio-handoff.h"
#include "meta-test/meta-context-test.h"
#include "tests/meta-test-utils.h"

/* configfs path of the secondary vkms card created by run-kvm-test.sh. */
#define SECOND_VKMS_CONNECTOR_STATUS \
  "/sys/kernel/config/vkms/mtsecond/connectors/connector0/status"
#define DRM_CONNECTOR_STATUS_CONNECTED "1"
#define DRM_CONNECTOR_STATUS_DISCONNECTED "2"

static MetaContext *test_context;

static void
backtrace_handler (int sig)
{
  void *frames[64];
  int n;

  n = backtrace (frames, G_N_ELEMENTS (frames));
  fprintf (stderr, "\n=== caught signal %d, backtrace (%d frames) ===\n", sig, n);
  fflush (stderr);
  backtrace_symbols_fd (frames, n, STDERR_FILENO);
  fflush (stderr);
  _exit (99);
}

static int
count_open_drm_fds (void)
{
  g_autoptr (GDir) dir = NULL;
  const char *name;
  int count = 0;

  dir = g_dir_open ("/proc/self/fd", 0, NULL);
  g_assert_nonnull (dir);
  while ((name = g_dir_read_name (dir)))
    {
      g_autofree char *path = NULL;
      g_autofree char *target = NULL;

      path = g_strdup_printf ("/proc/self/fd/%s", name);
      target = g_file_read_link (path, NULL);
      if (target && g_str_has_prefix (target, "/dev/dri/"))
        count++;
    }
  return count;
}

static guint
n_logical_monitors (MetaBackend *backend)
{
  MetaMonitorManager *monitor_manager =
    meta_backend_get_monitor_manager (backend);

  return g_list_length (
    meta_monitor_manager_get_logical_monitors (monitor_manager));
}

/* configfs attributes must be written directly (no temp-file+rename), so use a
 * plain write() rather than g_file_set_contents(). */
static void
write_configfs (const char *path,
                const char *value)
{
  int fd;
  ssize_t len = strlen (value);

  fd = open (path, O_WRONLY | O_CLOEXEC);
  if (fd < 0)
    g_error ("Failed to open %s: %s", path, g_strerror (errno));
  if (write (fd, value, len) != len)
    g_error ("Failed to write '%s' to %s: %s", value, path, g_strerror (errno));
  close (fd);
}

/*
 * The realistic vfio-handoff scenario: a primary (integrated) GPU keeps driving
 * the desktop while a secondary (discrete) GPU is handed to VFIO. The handoff
 * first *disables the secondary's output* (in production via a DisplayConfig
 * apply; here by disconnecting the secondary vkms connector, which mutter
 * handles as an ordinary hotplug) and only then removes the GPU. This test runs
 * with two vkms GPUs and validates that after disabling the secondary's output,
 * removing it does not crash, keeps the primary working, and releases the
 * secondary's DRM fd(s).
 */
static void
meta_test_gpu_suspend_secondary (void)
{
  MetaBackend *backend = meta_context_get_backend (test_context);
  MetaBackendNative *backend_native = META_BACKEND_NATIVE (backend);
  MetaRenderer *renderer = meta_backend_get_renderer (backend);
  MetaRendererNative *renderer_native = (MetaRendererNative *) renderer;
  MetaKms *kms = meta_backend_native_get_kms (backend_native);
  g_autoptr (GError) error = NULL;
  g_autofree char *secondary_path = NULL;
  MetaGpuKms *primary_gpu;
  MetaGpu *secondary_gpu = NULL;
  MetaKmsDevice *secondary_device;
  GList *gpus;
  GList *l;
  guint monitors_before;
  int wait_iterations;
  int fds_before;
  int fds_after;
  int fds_resumed;

  gpus = meta_backend_get_gpus (backend);
  g_assert_cmpuint (g_list_length (gpus), ==, 2);
  monitors_before = n_logical_monitors (backend);
  fds_before = count_open_drm_fds ();
  g_test_message ("Two GPUs, %u logical monitors, %d DRM fds before handoff",
                  monitors_before, fds_before);

  /* Step 1: disable the secondary's output by disconnecting its connector. */
  g_test_message ("Disconnecting the secondary vkms connector...");
  write_configfs (SECOND_VKMS_CONNECTOR_STATUS,
                  DRM_CONNECTOR_STATUS_DISCONNECTED);

  /* Let mutter process the hotplug and reconfigure without the secondary. */
  for (wait_iterations = 0; wait_iterations < 500; wait_iterations++)
    {
      if (n_logical_monitors (backend) < monitors_before)
        break;
      g_main_context_iteration (NULL, FALSE);
      g_usleep (5000);
    }
  g_assert_cmpuint (n_logical_monitors (backend), <, monitors_before);
  /* Drain pending work (view rebuild, page flips, lingering onscreens) so the
   * secondary's view/onscreen is fully released before the GPU is removed. */
  {
    int64_t end = g_get_monotonic_time () + G_USEC_PER_SEC;

    while (g_get_monotonic_time () < end)
      {
        g_main_context_iteration (NULL, FALSE);
        g_usleep (2000);
      }
  }
  g_test_message ("Secondary output disabled; %u logical monitors remain",
                  n_logical_monitors (backend));

  /* After the reconfigure the surviving primary is the connected card. */
  primary_gpu = meta_renderer_native_get_primary_gpu (renderer_native);
  g_assert_nonnull (primary_gpu);

  gpus = meta_backend_get_gpus (backend);
  g_assert_cmpuint (g_list_length (gpus), ==, 2);
  for (l = gpus; l; l = l->next)
    {
      if (l->data != (gpointer) primary_gpu)
        {
          secondary_gpu = META_GPU (l->data);
          break;
        }
    }
  g_assert_nonnull (secondary_gpu);
  secondary_device = meta_gpu_kms_get_kms_device ((MetaGpuKms *) secondary_gpu);
  g_assert_nonnull (secondary_device);
  secondary_path =
    g_strdup (meta_gpu_kms_get_file_path ((MetaGpuKms *) secondary_gpu));

  g_test_message ("Removing the (output-disabled) secondary GPU (%s)...",
                  secondary_path);

  /* Step 2: remove the secondary GPU (SuspendGPU teardown). */
  if (!meta_backend_native_suspend_gpu (backend_native, secondary_path, &error))
    g_error ("SuspendGPU failed for '%s': %s", secondary_path, error->message);

  /* The primary GPU survives and stays primary; the secondary is gone. */
  gpus = meta_backend_get_gpus (backend);
  g_assert_cmpuint (g_list_length (gpus), ==, 1);
  g_assert_true (gpus->data == (gpointer) primary_gpu);
  g_assert_cmpuint (g_list_length (meta_kms_get_devices (kms)), ==, 1);
  g_assert_true (meta_renderer_native_get_primary_gpu (renderer_native) ==
                 primary_gpu);

  /* The secondary GPU's DRM fd(s) must be released (by the output-disable and/or
   * the removal) so the card can be bound to VFIO. */
  fds_after = count_open_drm_fds ();
  g_test_message ("Handoff complete; DRM fds %d -> %d", fds_before, fds_after);
  g_assert_cmpint (fds_after, <, fds_before);

  /* Step 3: ResumeGPU. Reconnect the secondary's output and re-add the GPU, as
   * happens when the VM exits and the discrete GPU is handed back to mutter. */
  g_test_message ("Resuming: reconnecting and re-adding the secondary GPU...");
  write_configfs (SECOND_VKMS_CONNECTOR_STATUS, DRM_CONNECTOR_STATUS_CONNECTED);
  if (!meta_backend_native_resume_gpu (backend_native, secondary_path, &error))
    g_error ("ResumeGPU failed for '%s': %s", secondary_path, error->message);

  /* ResumeGPU now reloads the monitor manager itself, so the secondary's
   * monitor must come back WITHOUT an explicit reload here. */
  {
    int64_t end = g_get_monotonic_time () + G_USEC_PER_SEC;

    while (g_get_monotonic_time () < end)
      {
        g_main_context_iteration (NULL, FALSE);
        g_usleep (2000);
      }
  }

  /* Both GPUs are back, both monitors are present, the primary is unchanged,
   * and the DRM fds are restored. */
  g_assert_cmpuint (g_list_length (meta_backend_get_gpus (backend)), ==, 2);
  g_assert_cmpuint (n_logical_monitors (backend), ==, monitors_before);
  g_assert_true (meta_renderer_native_get_primary_gpu (renderer_native) ==
                 primary_gpu);
  fds_resumed = count_open_drm_fds ();
  g_test_message ("Resume complete; DRM fds %d -> %d (baseline %d)",
                  fds_after, fds_resumed, fds_before);
  g_assert_cmpint (fds_resumed, ==, fds_before);
}

/*
 * Reproduce the real-hardware crash. On the physical machine the handoff first
 * disables the discrete output with a monitors-config apply (the "drop" step).
 * That leaves the connector connected and the MetaMonitor alive, but with no
 * logical monitor, view or cursor. Removing the GPU then frees its CRTCs while
 * that surviving output still references them, so the next apply_monitors_config
 * dereferences a freed CRTC (meta_crtc_is_leased) and crashes the compositor.
 *
 * We mirror that exactly: disable the secondary's output (primary-only config),
 * then remove the secondary GPU, then apply a monitors config again.
 * meta_backend_remove_gpu must rebuild the monitor manager so the disabled
 * output is dropped and nothing references the freed CRTCs.
 */
static void
meta_test_gpu_suspend_active_secondary (void)
{
  MetaBackend *backend = meta_context_get_backend (test_context);
  MetaBackendNative *backend_native = META_BACKEND_NATIVE (backend);
  MetaRenderer *renderer = meta_backend_get_renderer (backend);
  MetaRendererNative *renderer_native = (MetaRendererNative *) renderer;
  MetaMonitorManager *monitor_manager =
    meta_backend_get_monitor_manager (backend);
  MetaMonitorConfigManager *config_manager =
    meta_monitor_manager_get_config_manager (monitor_manager);
  g_autoptr (GError) error = NULL;
  g_autofree char *secondary_path = NULL;
  MetaMonitorsConfig *primary_only;
  MetaGpuKms *primary_gpu;
  MetaGpu *secondary_gpu = NULL;
  GList *gpus;
  GList *l;

  gpus = meta_backend_get_gpus (backend);
  g_assert_cmpuint (g_list_length (gpus), ==, 2);
  g_assert_cmpuint (n_logical_monitors (backend), ==, 2);

  primary_gpu = meta_renderer_native_get_primary_gpu (renderer_native);
  g_assert_nonnull (primary_gpu);
  for (l = gpus; l; l = l->next)
    {
      if (l->data != (gpointer) primary_gpu)
        {
          secondary_gpu = META_GPU (l->data);
          break;
        }
    }
  g_assert_nonnull (secondary_gpu);
  secondary_path =
    g_strdup (meta_gpu_kms_get_file_path ((MetaGpuKms *) secondary_gpu));

  /* Step 1: disable the secondary's output, keeping its connector connected.
   * This is the "drop" step the real handoff performs before suspending. The
   * secondary's MetaMonitor survives but has no logical monitor/view/cursor. */
  g_test_message ("Disabling the secondary output (primary-only config)...");
  primary_only = meta_monitor_config_manager_create_fallback (config_manager);
  g_assert_nonnull (primary_only);
  if (!meta_monitor_manager_apply_monitors_config (monitor_manager,
                                                   primary_only,
                                                   META_MONITORS_CONFIG_METHOD_TEMPORARY,
                                                   &error))
    g_error ("Failed to apply primary-only config: %s", error->message);
  g_assert_cmpuint (n_logical_monitors (backend), ==, 1);
  g_assert_cmpuint (g_list_length (meta_backend_get_gpus (backend)), ==, 2);

  /* Step 2: remove the secondary GPU. Its disabled output still points at the
   * GPU's CRTCs; meta_backend_remove_gpu must rebuild the monitor manager so
   * those references are dropped before the CRTCs are freed. */
  g_test_message ("Removing the secondary GPU with its output disabled (%s)...",
                  secondary_path);
  if (!meta_backend_native_suspend_gpu (backend_native, secondary_path, &error))
    g_error ("SuspendGPU failed: %s", error->message);
  g_assert_cmpuint (g_list_length (meta_backend_get_gpus (backend)), ==, 1);
  g_assert_cmpuint (n_logical_monitors (backend), ==, 1);

  /* Step 3: apply a monitors config again — this is where the dangling CRTC was
   * dereferenced (find_unassigned_crtc -> meta_crtc_is_leased) on the real
   * hardware. It must not crash. */
  g_test_message ("Re-applying monitors config after removal...");
  meta_monitor_manager_reload (monitor_manager);
  {
    int64_t end = g_get_monotonic_time () + G_USEC_PER_SEC;

    while (g_get_monotonic_time () < end)
      {
        g_main_context_iteration (NULL, FALSE);
        g_usleep (2000);
      }
  }

  g_assert_cmpuint (g_list_length (meta_backend_get_gpus (backend)), ==, 1);
  g_assert_true (meta_renderer_native_get_primary_gpu (renderer_native) ==
                 primary_gpu);
  g_test_message ("No crash: disable + remove + re-apply is clean.");
}

/*
 * Validate the delegated-GPU render skip: when a GPU owns a connector listed in
 * MUTTER_VFIO_DELEGATE_CONNECTORS, mutter must NOT create a render device for it
 * (its output is scanned out by an external leased worker). We disconnect the
 * secondary's connector first so no monitor/view is requested for it (which
 * would otherwise emit a—fatal in tests—warning), then re-add the GPU with the
 * delegation env set and assert it comes back with no render device and no crash.
 */
static MetaGpuKms *
find_gpu_by_path (MetaBackend *backend,
                  const char  *path)
{
  GList *l;

  for (l = meta_backend_get_gpus (backend); l; l = l->next)
    {
      MetaGpuKms *gpu_kms = l->data;

      if (g_strcmp0 (meta_gpu_kms_get_file_path (gpu_kms), path) == 0)
        return gpu_kms;
    }
  return NULL;
}

static void
meta_test_gpu_delegated_no_render (void)
{
  MetaBackend *backend = meta_context_get_backend (test_context);
  MetaBackendNative *backend_native = META_BACKEND_NATIVE (backend);
  MetaRenderer *renderer = meta_backend_get_renderer (backend);
  MetaRendererNative *renderer_native = (MetaRendererNative *) renderer;
  g_autoptr (GError) error = NULL;
  g_autofree char *secondary_path = NULL;
  g_autofree char *connector_name = NULL;
  MetaGpuKms *primary_gpu;
  MetaGpu *secondary_gpu = NULL;
  MetaKmsDevice *kms_device;
  GList *gpus;
  GList *l;

  gpus = meta_backend_get_gpus (backend);
  g_assert_cmpuint (g_list_length (gpus), ==, 2);

  primary_gpu = meta_renderer_native_get_primary_gpu (renderer_native);
  for (l = gpus; l; l = l->next)
    {
      if (l->data != (gpointer) primary_gpu)
        {
          secondary_gpu = META_GPU (l->data);
          break;
        }
    }
  g_assert_nonnull (secondary_gpu);
  secondary_path =
    g_strdup (meta_gpu_kms_get_file_path ((MetaGpuKms *) secondary_gpu));
  kms_device = meta_gpu_kms_get_kms_device ((MetaGpuKms *) secondary_gpu);
  connector_name =
    g_strdup (meta_kms_connector_get_name (meta_kms_device_get_connectors (kms_device)->data));
  g_test_message ("Secondary '%s' connector '%s'", secondary_path, connector_name);

  /* Disconnect the secondary connector so no monitor/view is requested for it.
   * (The connected-and-delegated config-exclusion is still WIP; on real HW a
   * leftover create_view warning is non-fatal and DP-2 simply stays dark.) */
  write_configfs (SECOND_VKMS_CONNECTOR_STATUS, DRM_CONNECTOR_STATUS_DISCONNECTED);
  {
    int64_t end = g_get_monotonic_time () + G_USEC_PER_SEC;
    while (g_get_monotonic_time () < end)
      { g_main_context_iteration (NULL, FALSE); g_usleep (2000); }
  }

  /* Delegate this connector, then remove + re-add the GPU under the delegation
   * policy: the re-added GPU must get NO render device. */
  g_setenv ("MUTTER_VFIO_DELEGATE_CONNECTORS", connector_name, TRUE);
  g_test_message ("Delegated '%s'; suspending + resuming the secondary GPU...", connector_name);

  if (!meta_backend_native_suspend_gpu (backend_native, secondary_path, &error))
    g_error ("SuspendGPU failed: %s", error->message);
  if (!meta_backend_native_resume_gpu (backend_native, secondary_path, &error))
    g_error ("ResumeGPU failed: %s", error->message);

  {
    MetaGpuKms *readded = find_gpu_by_path (backend, secondary_path);
    g_assert_nonnull (readded);
    g_assert_null (meta_renderer_native_get_gpu_data (renderer_native, readded));
    g_test_message ("PASS: delegated GPU has no render device (no NVIDIA fds on real HW).");
  }

  /* Cleanup: undelegate, restore the render device, reconnect, 2 monitors. */
  g_unsetenv ("MUTTER_VFIO_DELEGATE_CONNECTORS");
  if (!meta_backend_native_suspend_gpu (backend_native, secondary_path, &error))
    g_error ("cleanup SuspendGPU failed: %s", error->message);
  if (!meta_backend_native_resume_gpu (backend_native, secondary_path, &error))
    g_error ("cleanup ResumeGPU failed: %s", error->message);
  {
    MetaGpuKms *restored = find_gpu_by_path (backend, secondary_path);
    g_assert_nonnull (restored);
    g_assert_nonnull (meta_renderer_native_get_gpu_data (renderer_native, restored));
  }
  write_configfs (SECOND_VKMS_CONNECTOR_STATUS, DRM_CONNECTOR_STATUS_CONNECTED);
  {
    int64_t end = g_get_monotonic_time () + G_USEC_PER_SEC;
    while (g_get_monotonic_time () < end)
      { g_main_context_iteration (NULL, FALSE); g_usleep (2000); }
  }
  meta_monitor_manager_reload (meta_backend_get_monitor_manager (backend));
}

/*
 * Validate meta_backend_native_lease_connector: after disabling a secondary
 * connector's output (freeing its CRTC), mutter can create a DRM lease for that
 * connector and hand the lease fd to an external process (the DP-2 worker).
 * This exercises the lessor path and confirms the underlying DRM device (vkms
 * here, nvidia-drm on real hardware) supports DRM leasing.
 */
static void
meta_test_gpu_lease_connector (void)
{
  MetaBackend *backend = meta_context_get_backend (test_context);
  MetaBackendNative *backend_native = META_BACKEND_NATIVE (backend);
  MetaRenderer *renderer = meta_backend_get_renderer (backend);
  MetaRendererNative *renderer_native = (MetaRendererNative *) renderer;
  MetaMonitorManager *monitor_manager =
    meta_backend_get_monitor_manager (backend);
  MetaMonitorConfigManager *config_manager =
    meta_monitor_manager_get_config_manager (monitor_manager);
  g_autoptr (GError) error = NULL;
  MetaMonitorsConfig *primary_only;
  MetaGpuKms *primary_gpu;
  g_autofree char *leased_path = NULL;
  GList *gpus;
  GList *l;
  int lease_fd = -1;
  uint32_t lessee_id = 0;
  gboolean leased = FALSE;

  gpus = meta_backend_get_gpus (backend);
  g_assert_cmpuint (g_list_length (gpus), ==, 2);

  primary_gpu = meta_renderer_native_get_primary_gpu (renderer_native);
  g_assert_nonnull (primary_gpu);

  /* Disable one monitor so its CRTC becomes free to lease. */
  primary_only = meta_monitor_config_manager_create_fallback (config_manager);
  g_assert_nonnull (primary_only);
  if (!meta_monitor_manager_apply_monitors_config (monitor_manager,
                                                   primary_only,
                                                   META_MONITORS_CONFIG_METHOD_TEMPORARY,
                                                   &error))
    g_error ("Failed to apply primary-only config: %s", error->message);
  g_assert_cmpuint (n_logical_monitors (backend), ==, 1);

  /* Lease whichever connector now has a free CRTC (the disabled one). */
  for (l = gpus; l && !leased; l = l->next)
    {
      MetaGpuKms *gpu_kms = l->data;
      const char *path = meta_gpu_kms_get_file_path (gpu_kms);
      MetaKmsDevice *kms_device = meta_gpu_kms_get_kms_device (gpu_kms);
      GList *c;

      for (c = meta_kms_device_get_connectors (kms_device); c && !leased; c = c->next)
        {
          MetaKmsConnector *connector = c->data;
          const char *name = meta_kms_connector_get_name (connector);
          g_autoptr (GError) try_error = NULL;

          if (meta_backend_native_lease_connector (backend_native, path, name,
                                                   &lease_fd, &lessee_id,
                                                   &try_error))
            {
              leased = TRUE;
              leased_path = g_strdup (path);
              g_test_message ("Leased connector '%s' on %s: fd=%d lessee_id=%u",
                              name, path, lease_fd, lessee_id);
            }
        }
    }

  g_assert_true (leased);
  g_assert_cmpint (lease_fd, >=, 0);
  g_assert_cmpuint (lessee_id, !=, 0);

  /* The lease fd must be a functional restricted DRM master exposing exactly
   * the leased connector + crtc (this is what the DP-2 worker drives). */
  {
    drmModeRes *lres = drmModeGetResources (lease_fd);
    g_assert_nonnull (lres);
    g_test_message ("Lease fd sees %d connectors, %d crtcs",
                    lres->count_connectors, lres->count_crtcs);
    g_assert_cmpint (lres->count_connectors, ==, 1);
    g_assert_cmpint (lres->count_crtcs, ==, 1);
    drmModeFreeResources (lres);
  }
  g_test_message ("DRM leasing works: lease fd is a functional restricted master.");

  /* Revoke via the backend helper (the path used on GPU handback). */
  if (!meta_backend_native_revoke_lease (backend_native, leased_path,
                                         lessee_id, &error))
    g_warning ("revoke lease failed: %s", error->message);
  close (lease_fd);

  /* Restore the 2-monitor layout for subsequent tests. */
  {
    MetaMonitorsConfig *linear =
      meta_monitor_config_manager_create_linear (config_manager);
    if (linear)
      meta_monitor_manager_apply_monitors_config (monitor_manager, linear,
                                                  META_MONITORS_CONFIG_METHOD_TEMPORARY,
                                                  &error);
    g_clear_error (&error);
  }
}

/*
 * Validate the delegated-output worker lifecycle end to end: after freeing a
 * secondary connector's CRTC, MetaDp2Delegate leases that connector and spawns
 * the external worker with the lease fd inherited as $DP2D_LEASE_FD. We point
 * the worker at a stub that proves it received a live fd at that number (writes
 * a marker if /proc/self/fd/$DP2D_LEASE_FD exists) then idles until killed.
 * meta_dp2_delegate_stop() SIGTERMs it and revokes the lease.
 */
static void
meta_test_gpu_dp2_delegate (void)
{
  MetaBackend *backend = meta_context_get_backend (test_context);
  MetaBackendNative *backend_native = META_BACKEND_NATIVE (backend);
  MetaMonitorManager *monitor_manager =
    meta_backend_get_monitor_manager (backend);
  MetaMonitorConfigManager *config_manager =
    meta_monitor_manager_get_config_manager (monitor_manager);
  MetaDp2Delegate *delegate;
  g_autoptr (GError) error = NULL;
  MetaMonitorsConfig *primary_only;
  g_autofree char *free_path = NULL;
  g_autofree char *free_conn = NULL;
  g_autofree char *stub_path = NULL;
  g_autofree char *marker_path = NULL;
  const char *stub =
    "#!/bin/sh\n"
    "if [ -e \"/proc/self/fd/${DP2D_LEASE_FD}\" ]; then : > \"${DP2D_MARKER}\"; fi\n"
    "exec sleep 60\n";
  GList *gpus;
  GList *l;
  int64_t end;

  delegate = meta_backend_native_get_dp2_delegate (backend_native);
  g_assert_nonnull (delegate);
  g_assert_false (meta_dp2_delegate_is_running (delegate));

  gpus = meta_backend_get_gpus (backend);
  g_assert_cmpuint (g_list_length (gpus), ==, 2);

  /* Disable one monitor so its CRTC becomes free to lease. */
  primary_only = meta_monitor_config_manager_create_fallback (config_manager);
  g_assert_nonnull (primary_only);
  if (!meta_monitor_manager_apply_monitors_config (monitor_manager, primary_only,
                                                   META_MONITORS_CONFIG_METHOD_TEMPORARY,
                                                   &error))
    g_error ("Failed to apply primary-only config: %s", error->message);
  g_assert_cmpuint (n_logical_monitors (backend), ==, 1);

  /* Find whichever connector now has a free CRTC (probe by leasing+revoking),
   * so this test does not depend on which monitor the fallback config keeps. */
  for (l = gpus; l && !free_conn; l = l->next)
    {
      MetaGpuKms *gpu_kms = l->data;
      const char *path = meta_gpu_kms_get_file_path (gpu_kms);
      MetaKmsDevice *kms_device = meta_gpu_kms_get_kms_device (gpu_kms);
      GList *c;

      for (c = meta_kms_device_get_connectors (kms_device);
           c && !free_conn; c = c->next)
        {
          MetaKmsConnector *connector = c->data;
          const char *name = meta_kms_connector_get_name (connector);
          int probe_fd = -1;
          uint32_t probe_lessee = 0;
          g_autoptr (GError) probe_error = NULL;

          if (meta_backend_native_lease_connector (backend_native, path, name,
                                                   &probe_fd, &probe_lessee,
                                                   &probe_error))
            {
              close (probe_fd);
              meta_backend_native_revoke_lease (backend_native, path,
                                                probe_lessee, NULL);
              free_path = g_strdup (path);
              free_conn = g_strdup (name);
            }
        }
    }
  g_assert_nonnull (free_conn);
  g_test_message ("Delegating connector '%s' on %s", free_conn, free_path);

  /* Point the delegate at a stub worker + a marker path (inherited via env). */
  stub_path = g_build_filename (g_get_tmp_dir (), "dp2d-test-stub.sh", NULL);
  marker_path = g_build_filename (g_get_tmp_dir (), "dp2d-test-stub.marker", NULL);
  g_unlink (marker_path);
  if (!g_file_set_contents (stub_path, stub, -1, &error))
    g_error ("Failed to write worker stub: %s", error->message);
  g_assert_cmpint (g_chmod (stub_path, 0755), ==, 0);
  g_setenv ("META_DP2D_WORKER", stub_path, TRUE);
  g_setenv ("DP2D_MARKER", marker_path, TRUE);

  /* Start: lease connector + spawn worker with the lease fd inherited. */
  if (!meta_dp2_delegate_start (delegate, free_path, free_conn, &error))
    g_error ("dp2 delegate start failed: %s", error->message);
  g_assert_true (meta_dp2_delegate_is_running (delegate));
  g_assert_cmpstr (meta_dp2_delegate_get_device_path (delegate), ==, free_path);

  /* Wait for the worker to prove it received the lease fd at $DP2D_LEASE_FD. */
  end = g_get_monotonic_time () + 5 * G_USEC_PER_SEC;
  while (!g_file_test (marker_path, G_FILE_TEST_EXISTS) &&
         g_get_monotonic_time () < end)
    {
      g_main_context_iteration (NULL, FALSE);
      g_usleep (5000);
    }
  g_assert_true (g_file_test (marker_path, G_FILE_TEST_EXISTS));
  g_test_message ("Worker spawned and inherited the lease fd (marker present).");

  /* Stop: SIGTERM the worker + revoke the lease. */
  g_clear_error (&error);
  if (!meta_dp2_delegate_stop (delegate, &error))
    g_error ("dp2 delegate stop failed: %s", error->message);
  g_assert_false (meta_dp2_delegate_is_running (delegate));
  g_assert_null (meta_dp2_delegate_get_device_path (delegate));
  g_test_message ("Worker stopped and lease revoked.");

  g_unsetenv ("META_DP2D_WORKER");
  g_unsetenv ("DP2D_MARKER");
  g_unlink (marker_path);
  g_unlink (stub_path);

  /* Restore the 2-monitor layout for subsequent tests. */
  {
    MetaMonitorsConfig *linear =
      meta_monitor_config_manager_create_linear (config_manager);
    if (linear)
      meta_monitor_manager_apply_monitors_config (monitor_manager, linear,
                                                  META_MONITORS_CONFIG_METHOD_TEMPORARY,
                                                  &error);
    g_clear_error (&error);
  }
}

/*
 * Validate the private SuspendGPU/ResumeGPU session-bus interface end to end:
 * the name is owned, the object is exported, the method dispatches into the
 * backend, and errors propagate back over D-Bus. The client and the exported
 * object live in the same thread, so the call must be made asynchronously while
 * iterating the main context, otherwise the handler would never run.
 */
typedef struct
{
  gboolean done;
  GAsyncResult *result;
} CallData;

static void
on_call_reply (GObject      *source,
               GAsyncResult *res,
               gpointer      user_data)
{
  CallData *data = user_data;

  data->result = g_object_ref (res);
  data->done = TRUE;
}

static void
meta_test_vfio_handoff_dbus (void)
{
  MetaBackend *backend = meta_context_get_backend (test_context);
  MetaBackendNative *backend_native = META_BACKEND_NATIVE (backend);
  g_autoptr (MetaVfioHandoff) handoff = NULL;
  g_autoptr (GDBusConnection) connection = NULL;
  g_autoptr (GDBusProxy) proxy = NULL;
  g_autoptr (GError) error = NULL;
  g_autoptr (GVariant) result = NULL;
  CallData call_data = { FALSE, NULL };
  int64_t end;

  handoff = meta_vfio_handoff_new (backend_native);

  /* Pump the default context so g_bus_own_name() acquires the name and exports
   * the object. */
  end = g_get_monotonic_time () + 3 * G_USEC_PER_SEC;
  while (g_get_monotonic_time () < end)
    {
      g_main_context_iteration (NULL, FALSE);
      g_usleep (2000);
    }

  connection = g_bus_get_sync (G_BUS_TYPE_SESSION, NULL, &error);
  g_assert_no_error (error);

  proxy = g_dbus_proxy_new_sync (connection,
                                 G_DBUS_PROXY_FLAGS_DO_NOT_AUTO_START |
                                 G_DBUS_PROXY_FLAGS_DO_NOT_LOAD_PROPERTIES |
                                 G_DBUS_PROXY_FLAGS_DO_NOT_CONNECT_SIGNALS,
                                 NULL,
                                 "org.gnome.Mutter.VfioHandoff",
                                 "/org/gnome/Mutter/VfioHandoff",
                                 "org.gnome.Mutter.VfioHandoff",
                                 NULL, &error);
  g_assert_no_error (error);
  g_assert_nonnull (proxy);

  /* Calling SuspendGPU on a device that is not present must dispatch into the
   * backend and come back as an error over D-Bus. This proves the whole path
   * (name owned -> object exported -> method dispatched -> error propagated). */
  g_dbus_proxy_call (proxy, "SuspendGPU",
                     g_variant_new ("(s)", "/dev/dri/does-not-exist-vfio"),
                     G_DBUS_CALL_FLAGS_NONE, 5000, NULL,
                     on_call_reply, &call_data);
  while (!call_data.done)
    g_main_context_iteration (NULL, TRUE);

  result = g_dbus_proxy_call_finish (proxy, call_data.result, &error);
  g_clear_object (&call_data.result);

  g_assert_null (result);
  g_assert_nonnull (error);
  g_test_message ("D-Bus SuspendGPU(bogus) failed as expected: %s", error->message);
  g_assert_nonnull (strstr (error->message, "is not present"));
}

static void
init_tests (void)
{
  g_test_add_func ("/backends/native/kms/gpu/lease-connector",
                   meta_test_gpu_lease_connector);
  g_test_add_func ("/backends/native/kms/gpu/dp2-delegate",
                   meta_test_gpu_dp2_delegate);
  g_test_add_func ("/backends/native/kms/gpu/delegated-no-render",
                   meta_test_gpu_delegated_no_render);
  g_test_add_func ("/backends/native/kms/gpu/suspend-resume-secondary",
                   meta_test_gpu_suspend_secondary);
  g_test_add_func ("/backends/native/kms/gpu/suspend-active-secondary",
                   meta_test_gpu_suspend_active_secondary);
  g_test_add_func ("/backends/native/kms/gpu/vfio-handoff-dbus",
                   meta_test_vfio_handoff_dbus);
}

int
main (int    argc,
      char **argv)
{
  g_autoptr (MetaContext) context = NULL;

  signal (SIGTRAP, backtrace_handler);
  signal (SIGSEGV, backtrace_handler);
  signal (SIGABRT, backtrace_handler);

  context = test_context =
    meta_create_test_context (META_CONTEXT_TEST_TYPE_VKMS,
                              META_CONTEXT_TEST_FLAG_NO_X11);
  g_assert_true (meta_context_configure (context, &argc, &argv, NULL));

  init_tests ();

  return meta_context_test_run_tests (META_CONTEXT_TEST (context),
                                      META_TEST_RUN_FLAG_CAN_SKIP);
}
