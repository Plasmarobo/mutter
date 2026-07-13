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
 * MetaDp2Delegate manages the external DP-2 worker ("dp2d") in the delegated-
 * output mode. In that mode the compositor deliberately never loads the NVIDIA
 * userspace (glvnd is forced to the Mesa vendor and the dGPU render device is
 * skipped), so *something else* must drive the central monitor while gnome-
 * shell keeps running. That something is dp2d: a small, killable process that
 *
 *   1. is handed a DRM *lease* of DP-2's connector+CRTC by mutter (so it does
 *      not need full card1 master and cannot touch anything else), and
 *   2. is the sole holder of the NVIDIA userspace on the host — which means it
 *      can simply be killed to release the dGPU for VFIO passthrough.
 *
 * Lifecycle: meta_dp2_delegate_start() leases the connector and spawns dp2d
 * with the lease fd inherited as $DP2D_LEASE_FD. meta_dp2_delegate_stop()
 * SIGTERMs the worker and revokes the lease. SuspendGPU calls stop() first so
 * the lease is gone before the GPU is removed.
 */

#include "config.h"

#include "backends/native/meta-dp2-delegate.h"

#include <errno.h>
#include <fcntl.h>
#include <gio/gio.h>
#include <signal.h>
#include <string.h>
#include <sys/socket.h>
#include <drm_fourcc.h>
#include <xf86drmMode.h>

#include "backends/meta-backend-private.h"
#include "backends/meta-crtc.h"
#include "backends/meta-monitor-manager-private.h"
#include "backends/meta-renderer.h"
#include "backends/meta-stage-private.h"
#include "backends/meta-virtual-monitor.h"
#include "backends/native/meta-backend-native-private.h"
#include "backends/native/meta-gpu-kms.h"
#include "backends/native/meta-kms-connector.h"
#include "backends/native/meta-kms-device.h"
#include "backends/native/meta-kms-mode.h"
#include "clutter/clutter.h"
#include "cogl/cogl.h"
#include "meta/meta-backend.h"

/* fd numbers the lease + producer socket appear as inside the worker */
#define DP2D_CHILD_LEASE_FD 3
#define DP2D_CHILD_PRODUCER_FD 4
/* default worker binary; overridable via $META_DP2D_WORKER */
#define DP2D_DEFAULT_WORKER "dp2d"
#define DP2_DRM_FORMAT_XRGB8888 0x34325258

struct _MetaDp2Delegate
{
  GObject parent;

  MetaBackendNative *backend_native; /* not owned */

  GSubprocess *worker;               /* the running dp2d, or NULL */
  char        *device_path;          /* leased DRM device, or NULL */
  uint32_t     lessee_id;            /* lease id for revoke */
  gboolean     have_lease;

  /* live-content producer: the delegated central monitor is rendered on the
   * iGPU as a virtual monitor, blitted into a shared iGPU dma-buf each frame,
   * and streamed to dp2d over a socketpair. All best-effort: if any of this
   * fails the worker still runs and shows its test pattern. */
  MetaVirtualMonitor *virtual_monitor; /* owned */
  CoglDmaBufHandle   *dmabuf_handle;   /* owned; shared iGPU buffer */
  MetaStage          *stage;           /* not owned */
  ClutterStageView   *view;            /* not owned; virtual monitor's view */
  MetaStageWatch     *watch;           /* per-frame paint hook */
  int                 producer_fd;     /* our end of the socketpair, or -1 */
  int                 prod_w;
  int                 prod_h;
  uint32_t            frame_seq;
  gboolean            blit_warned;
  gulong              monitors_changed_id;
};

G_DEFINE_FINAL_TYPE (MetaDp2Delegate, meta_dp2_delegate, G_TYPE_OBJECT)

static void
on_worker_exited (GObject      *source,
                  GAsyncResult *result,
                  gpointer      user_data)
{
  GSubprocess *worker = G_SUBPROCESS (source);
  g_autoptr (GError) error = NULL;

  if (!g_subprocess_wait_finish (worker, result, &error))
    {
      if (!g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
        g_warning ("Dp2Delegate: waiting on worker failed: %s", error->message);
      return;
    }

  if (g_subprocess_get_if_signaled (worker))
    g_message ("Dp2Delegate: worker terminated by signal %d",
               g_subprocess_get_term_sig (worker));
  else
    g_message ("Dp2Delegate: worker exited with status %d",
               g_subprocess_get_exit_status (worker));
}

MetaDp2Delegate *
meta_dp2_delegate_new (MetaBackendNative *backend_native)
{
  MetaDp2Delegate *self;

  self = g_object_new (META_TYPE_DP2_DELEGATE, NULL);
  self->backend_native = backend_native;

  return self;
}

gboolean
meta_dp2_delegate_is_running (MetaDp2Delegate *self)
{
  return self->worker != NULL;
}

const char *
meta_dp2_delegate_get_device_path (MetaDp2Delegate *self)
{
  return self->worker ? self->device_path : NULL;
}

/* ---------------------------------------------------------------------------
 * Live-content producer
 * ------------------------------------------------------------------------- */

typedef struct _Dp2FrameMeta
{
  uint32_t width;
  uint32_t height;
  uint32_t format;
  uint32_t stride;
  uint64_t modifier;
} Dp2FrameMeta;

/* Send the shared buffer's dma-buf fd (+ metadata) to the worker once. */
static gboolean
send_dmabuf_fd (int sock, int fd, const Dp2FrameMeta *meta)
{
  struct msghdr msg = { 0 };
  struct iovec iov = { .iov_base = (void *) meta, .iov_len = sizeof *meta };
  char cbuf[CMSG_SPACE (sizeof (int))] = { 0 };
  struct cmsghdr *cm;

  msg.msg_iov = &iov;
  msg.msg_iovlen = 1;
  msg.msg_control = cbuf;
  msg.msg_controllen = sizeof cbuf;
  cm = CMSG_FIRSTHDR (&msg);
  cm->cmsg_level = SOL_SOCKET;
  cm->cmsg_type = SCM_RIGHTS;
  cm->cmsg_len = CMSG_LEN (sizeof (int));
  memcpy (CMSG_DATA (cm), &fd, sizeof fd);

  return sendmsg (sock, &msg, 0) >= 0;
}

static gboolean
find_connector_geometry (MetaBackendNative *backend_native,
                         const char        *device_path,
                         const char        *connector_name,
                         int               *out_width,
                         int               *out_height,
                         float             *out_refresh)
{
  MetaBackend *backend = META_BACKEND (backend_native);
  GList *l;

  for (l = meta_backend_get_gpus (backend); l; l = l->next)
    {
      MetaGpuKms *gpu_kms = l->data;
      MetaKmsDevice *kms_device;
      GList *c;

      if (g_strcmp0 (meta_gpu_kms_get_file_path (gpu_kms), device_path) != 0)
        continue;

      kms_device = meta_gpu_kms_get_kms_device (gpu_kms);
      for (c = meta_kms_device_get_connectors (kms_device); c; c = c->next)
        {
          MetaKmsConnector *connector = c->data;
          const MetaKmsConnectorState *state;
          MetaKmsMode *best = NULL;
          const drmModeModeInfo *best_dm = NULL;
          long best_area = -1;
          int best_refresh = 0;
          GList *m;

          if (g_strcmp0 (meta_kms_connector_get_name (connector),
                         connector_name) != 0)
            continue;

          /* Prefer the highest-refresh mode at the maximum resolution so the
           * delegated central monitor runs at e.g. 3840x2160@144. */
          state = meta_kms_connector_get_current_state (connector);
          if (state)
            {
              for (m = state->modes; m; m = m->next)
                {
                  MetaKmsMode *km = m->data;
                  const drmModeModeInfo *dm = meta_kms_mode_get_drm_mode (km);
                  long area;

                  if (!dm)
                    continue;
                  area = (long) dm->hdisplay * dm->vdisplay;
                  if (area > best_area ||
                      (area == best_area && dm->vrefresh > best_refresh))
                    {
                      best = km;
                      best_dm = dm;
                      best_area = area;
                      best_refresh = dm->vrefresh;
                    }
                }
            }
          if (!best)
            {
              best = meta_kms_connector_get_preferred_mode (connector);
              best_dm = best ? meta_kms_mode_get_drm_mode (best) : NULL;
            }
          if (!best)
            return FALSE;

          *out_width = meta_kms_mode_get_width (best);
          *out_height = meta_kms_mode_get_height (best);
          *out_refresh = (best_dm && best_dm->vrefresh) ?
            (float) best_dm->vrefresh : 60.0f;
          return TRUE;
        }
    }

  return FALSE;
}

/* Per-frame: blit the virtual monitor's composited view into the shared iGPU
 * dma-buf and ping the worker. Runs in the compositor paint loop, so the ping
 * is non-blocking. */
static void
on_view_painted (MetaStage        *stage,
                 ClutterStageView *view,
                 const MtkRegion  *redraw_clip,
                 ClutterFrame     *frame,
                 gpointer          user_data)
{
  MetaDp2Delegate *self = user_data;
  CoglFramebuffer *src;
  CoglFramebuffer *dst;
  g_autoptr (GError) error = NULL;
  uint32_t seq;

  if (!self->dmabuf_handle || self->producer_fd < 0)
    return;

  src = clutter_stage_view_get_framebuffer (view);
  dst = cogl_dma_buf_handle_get_framebuffer (self->dmabuf_handle);

  if (!cogl_framebuffer_blit (src, dst, 0, 0, 0, 0,
                              self->prod_w, self->prod_h, &error))
    {
      if (!self->blit_warned)
        {
          g_warning ("Dp2Delegate: blit to shared buffer failed: %s",
                     error->message);
          self->blit_warned = TRUE;
        }
      return;
    }
  cogl_framebuffer_flush (dst);

  seq = self->frame_seq++;
  if (send (self->producer_fd, &seq, sizeof seq,
            MSG_NOSIGNAL | MSG_DONTWAIT) < 0)
    {
      /* EAGAIN (worker behind) or EPIPE (worker gone): ignore. */
    }
}

/* A reconfigure (e.g. restoring monitor rotations, or the user rearranging
 * displays) recreates stage views, leaving our watch attached to a dead view.
 * Re-resolve the virtual monitor's view via its stable CRTC and re-attach. */
static void
on_monitors_changed (MetaMonitorManager *monitor_manager,
                     gpointer            user_data)
{
  MetaDp2Delegate *self = user_data;
  MetaRenderer *renderer;
  MetaCrtc *crtc;
  MetaRendererView *renderer_view;
  ClutterStageView *view;

  if (!self->virtual_monitor || !self->stage)
    return;

  renderer = meta_backend_get_renderer (META_BACKEND (self->backend_native));
  crtc = meta_virtual_monitor_get_crtc (self->virtual_monitor);
  renderer_view = meta_renderer_get_view_for_crtc (renderer, crtc);
  view = renderer_view ? CLUTTER_STAGE_VIEW (renderer_view) : NULL;

  if (view == self->view)
    return;

  if (self->watch)
    {
      meta_stage_remove_watch (self->stage, self->watch);
      self->watch = NULL;
    }
  self->view = view;
  if (view)
    {
      self->watch = meta_stage_watch_view (self->stage, view,
                                           META_STAGE_WATCH_AFTER_PAINT,
                                           on_view_painted, self);
      g_message ("Dp2Delegate: re-attached frame watch after reconfigure");
    }
}

static void
dp2_delegate_teardown_producer (MetaDp2Delegate *self)
{
  if (self->monitors_changed_id)
    {
      MetaMonitorManager *monitor_manager =
        meta_backend_get_monitor_manager (META_BACKEND (self->backend_native));

      if (monitor_manager)
        g_clear_signal_handler (&self->monitors_changed_id, monitor_manager);
      self->monitors_changed_id = 0;
    }

  if (self->watch && self->stage)
    meta_stage_remove_watch (self->stage, self->watch);
  self->watch = NULL;
  self->stage = NULL;
  self->view = NULL;

  if (self->producer_fd >= 0)
    {
      close (self->producer_fd);
      self->producer_fd = -1;
    }

  g_clear_pointer (&self->dmabuf_handle, cogl_dma_buf_handle_free);

  if (self->virtual_monitor)
    {
      MetaMonitorManager *monitor_manager =
        meta_backend_get_monitor_manager (META_BACKEND (self->backend_native));

      g_clear_object (&self->virtual_monitor);
      if (monitor_manager)
        meta_monitor_manager_reload (monitor_manager);
    }

  self->prod_w = 0;
  self->prod_h = 0;
  self->frame_seq = 0;
  self->blit_warned = FALSE;
}

/*
 * Create a virtual monitor for the delegated connector (rendered on the primary
 * iGPU renderer) plus a shared iGPU dma-buf to blit its content into each
 * frame. On success fills the producer state and returns the worker end of the
 * socketpair in @out_worker_fd. Best-effort: returns FALSE (producer state left
 * clean) if dma-buf sharing is unavailable; the worker then shows its test
 * pattern.
 */
static gboolean
dp2_delegate_setup_producer (MetaDp2Delegate  *self,
                             const char       *device_path,
                             const char       *connector_name,
                             int              *out_worker_fd,
                             GError          **error)
{
  MetaBackend *backend = META_BACKEND (self->backend_native);
  MetaMonitorManager *monitor_manager =
    meta_backend_get_monitor_manager (backend);
  MetaRenderer *renderer = meta_backend_get_renderer (backend);
  ClutterBackend *clutter_backend = meta_backend_get_clutter_backend (backend);
  CoglContext *cogl_context =
    clutter_backend_get_cogl_context (clutter_backend);
  CoglRenderer *cogl_renderer = cogl_context_get_renderer (cogl_context);
  g_autoptr (MetaVirtualMonitorInfo) info = NULL;
  MetaVirtualMonitor *virtual_monitor;
  MetaCrtc *crtc;
  MetaRendererView *renderer_view;
  ClutterStageView *view;
  CoglFramebuffer *view_fb;
  CoglDmaBufHandle *dmabuf_handle;
  uint64_t linear_modifier = DRM_FORMAT_MOD_LINEAR;
  int width = 1920, height = 1080;
  float refresh = 60.0f;
  int sv[2];

  if (!cogl_renderer_is_dma_buf_supported (cogl_renderer))
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                           "dma-buf sharing is not supported by the renderer");
      return FALSE;
    }

  if (!find_connector_geometry (self->backend_native, device_path,
                                connector_name, &width, &height, &refresh))
    g_message ("Dp2Delegate: no preferred mode for '%s'; using %dx%d",
               connector_name, width, height);

  info = meta_virtual_monitor_info_new (width, height, refresh,
                                        "vfio-handoff",
                                        "DP-2 delegate", connector_name);
  virtual_monitor =
    meta_monitor_manager_create_virtual_monitor (monitor_manager, info, error);
  if (!virtual_monitor)
    return FALSE;
  meta_monitor_manager_reload (monitor_manager);

  crtc = meta_virtual_monitor_get_crtc (virtual_monitor);
  renderer_view = meta_renderer_get_view_for_crtc (renderer, crtc);
  if (!renderer_view)
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                           "virtual monitor produced no renderer view");
      g_object_unref (virtual_monitor);
      meta_monitor_manager_reload (monitor_manager);
      return FALSE;
    }
  view = CLUTTER_STAGE_VIEW (renderer_view);
  view_fb = clutter_stage_view_get_framebuffer (view);

  /* Allocate the shared buffer at the view framebuffer's exact size (handles
   * scaling) so the per-frame blit is 1:1. */
  self->prod_w = cogl_framebuffer_get_width (view_fb);
  self->prod_h = cogl_framebuffer_get_height (view_fb);

  /* Allocate LINEAR: the buffer is shared cross-GPU (iGPU -> dGPU/dp2d) where
   * tiled/vendor modifiers are not mutually understood, so linear is the safe
   * common layout. */
  dmabuf_handle = cogl_renderer_create_dma_buf (cogl_renderer,
                                                COGL_PIXEL_FORMAT_BGRX_8888,
                                                &linear_modifier, 1,
                                                self->prod_w, self->prod_h,
                                                error);
  if (!dmabuf_handle)
    {
      g_object_unref (virtual_monitor);
      meta_monitor_manager_reload (monitor_manager);
      self->prod_w = self->prod_h = 0;
      return FALSE;
    }

  if (socketpair (AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0)
    {
      g_set_error (error, G_IO_ERROR, g_io_error_from_errno (errno),
                   "socketpair failed: %s", g_strerror (errno));
      cogl_dma_buf_handle_free (dmabuf_handle);
      g_object_unref (virtual_monitor);
      meta_monitor_manager_reload (monitor_manager);
      self->prod_w = self->prod_h = 0;
      return FALSE;
    }

  /* our end must never block the compositor's paint loop */
  fcntl (sv[0], F_SETFL, fcntl (sv[0], F_GETFL, 0) | O_NONBLOCK);

  self->virtual_monitor = virtual_monitor;
  self->dmabuf_handle = dmabuf_handle;
  self->view = view;
  self->producer_fd = sv[0];
  *out_worker_fd = sv[1];
  return TRUE;
}

gboolean
meta_dp2_delegate_start (MetaDp2Delegate  *self,
                         const char       *device_path,
                         const char       *connector_name,
                         GError          **error)
{
  g_autoptr (GSubprocessLauncher) launcher = NULL;
  g_autoptr (GSubprocess) worker = NULL;
  g_autofree char *fd_str = NULL;
  const char *worker_path;
  MetaBackend *backend = META_BACKEND (self->backend_native);
  gboolean have_producer = FALSE;
  int worker_fd = -1;
  int lease_fd = -1;
  uint32_t lessee_id = 0;

  if (self->worker)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_BUSY,
                   "DP-2 worker is already running for '%s'",
                   self->device_path);
      return FALSE;
    }

  if (!meta_backend_native_lease_connector (self->backend_native,
                                            device_path, connector_name,
                                            &lease_fd, &lessee_id, error))
    return FALSE;

  worker_path = g_getenv ("META_DP2D_WORKER");
  if (!worker_path || !*worker_path)
    worker_path = DP2D_DEFAULT_WORKER;

  /* Best-effort live-content producer. If it fails, dp2d still runs and shows
   * its test pattern. */
  {
    g_autoptr (GError) producer_error = NULL;

    have_producer = dp2_delegate_setup_producer (self, device_path,
                                                 connector_name, &worker_fd,
                                                 &producer_error);
    if (!have_producer)
      g_message ("Dp2Delegate: live producer unavailable (%s); "
                 "worker will show its test pattern",
                 producer_error ? producer_error->message : "unknown");
  }

  launcher = g_subprocess_launcher_new (G_SUBPROCESS_FLAGS_NONE);

  /* Move the lease fd into the child at a known number and tell dp2d to use it
   * instead of opening card1 / drmSetMaster. take_fd() takes ownership of
   * lease_fd; it is closed in this process when the launcher is unreffed. */
  g_subprocess_launcher_take_fd (launcher, lease_fd, DP2D_CHILD_LEASE_FD);
  fd_str = g_strdup_printf ("%d", DP2D_CHILD_LEASE_FD);
  g_subprocess_launcher_setenv (launcher, "DP2D_LEASE_FD", fd_str, TRUE);

  /* If we set up a producer, hand its socketpair end to dp2d too. */
  if (have_producer)
    {
      g_autofree char *pfd_str =
        g_strdup_printf ("%d", DP2D_CHILD_PRODUCER_FD);

      g_subprocess_launcher_take_fd (launcher, worker_fd,
                                     DP2D_CHILD_PRODUCER_FD);
      g_subprocess_launcher_setenv (launcher, "DP2D_PRODUCER_FD", pfd_str, TRUE);
    }

  /* dp2d IS the killable NVIDIA holder: it must use the real NVIDIA EGL vendor
   * to scan out on the dGPU. In delegated mode mutter runs with glvnd forced to
   * the Mesa-only vendor list (so the compositor never loads libnvidia); that
   * override must NOT be inherited by dp2d or it could not drive the dGPU. */
  g_subprocess_launcher_unsetenv (launcher, "__EGL_VENDOR_LIBRARY_FILENAMES");
  g_subprocess_launcher_unsetenv (launcher, "__EGL_VENDOR_LIBRARY_DIRS");
  /* dp2d is not itself a delegated compositor; drop the marker too. */
  g_subprocess_launcher_unsetenv (launcher, "MUTTER_VFIO_DELEGATE_CONNECTORS");

  worker = g_subprocess_launcher_spawn (launcher, error, worker_path, NULL);
  if (!worker)
    {
      /* spawn failed: the lease fd was taken by the launcher and is closed on
       * unref, but the kernel-side lease persists until revoked. */
      g_autoptr (GError) revoke_error = NULL;
      if (!meta_backend_native_revoke_lease (self->backend_native, device_path,
                                             lessee_id, &revoke_error))
        g_warning ("Dp2Delegate: failed to revoke lease after spawn failure: %s",
                   revoke_error->message);
      if (have_producer)
        dp2_delegate_teardown_producer (self);
      return FALSE;
    }

  self->worker = g_steal_pointer (&worker);
  self->device_path = g_strdup (device_path);
  self->lessee_id = lessee_id;
  self->have_lease = TRUE;

  /* Log the worker's exit; user_data is intentionally NULL so this is safe even
   * if the delegate is disposed while the async wait is still pending. */
  g_subprocess_wait_async (self->worker, NULL, on_worker_exited, NULL);

  /* Hand the worker the shared buffer and start feeding it composited frames. */
  if (have_producer)
    {
      ClutterActor *stage_actor = meta_backend_get_stage (backend);
      int fd = cogl_dma_buf_handle_get_fd (self->dmabuf_handle, 0);
      int stride = cogl_dma_buf_handle_get_stride (self->dmabuf_handle, 0);
      uint64_t modifier = cogl_dma_buf_handle_get_modifier (self->dmabuf_handle);
      Dp2FrameMeta meta = { (uint32_t) self->prod_w, (uint32_t) self->prod_h,
                            DP2_DRM_FORMAT_XRGB8888, (uint32_t) stride,
                            modifier };

      if (!send_dmabuf_fd (self->producer_fd, fd, &meta))
        g_warning ("Dp2Delegate: failed to send shared buffer to worker: %s",
                   g_strerror (errno));

      self->stage = META_STAGE (stage_actor);
      self->watch = meta_stage_watch_view (self->stage, self->view,
                                           META_STAGE_WATCH_AFTER_PAINT,
                                           on_view_painted, self);
      self->monitors_changed_id =
        g_signal_connect (meta_backend_get_monitor_manager (backend),
                          "monitors-changed-internal",
                          G_CALLBACK (on_monitors_changed), self);

      g_message ("Dp2Delegate: live producer active (%dx%d shared iGPU buffer)",
                 self->prod_w, self->prod_h);
    }

  g_message ("Dp2Delegate: started worker '%s' for connector '%s' on '%s' "
             "(lease fd %d -> child fd %d, lessee %u)",
             worker_path, connector_name, device_path,
             lease_fd, DP2D_CHILD_LEASE_FD, lessee_id);
  return TRUE;
}

gboolean
meta_dp2_delegate_stop (MetaDp2Delegate  *self,
                        GError          **error)
{
  gboolean ok = TRUE;

  /* Stop feeding the worker and drop the virtual monitor + shared buffer
   * before touching the lease/worker. */
  dp2_delegate_teardown_producer (self);

  /* Revoke the lease *first*, while it (and the worker) still exist, so the
   * lessor's CRTC bookkeeping is updated and drmModeRevokeLease succeeds. If we
   * killed the worker first, closing its inherited lease fd would already
   * destroy the kernel lease and the revoke would report ENOENT. A revoke
   * failure here (e.g. the GPU is already gone) is not fatal: the connector is
   * reclaimed either way. */
  if (self->have_lease)
    {
      g_autoptr (GError) revoke_error = NULL;

      if (!meta_backend_native_revoke_lease (self->backend_native,
                                             self->device_path,
                                             self->lessee_id, &revoke_error))
        g_message ("Dp2Delegate: revoke lease on '%s': %s",
                   self->device_path, revoke_error->message);
      self->have_lease = FALSE;
    }

  if (self->worker)
    {
      g_message ("Dp2Delegate: stopping worker for '%s'", self->device_path);
      g_subprocess_send_signal (self->worker, SIGTERM);
      /* dp2d handles SIGTERM and exits within a frame; wait so a subsequent
       * SuspendGPU sees the worker (and its fds) fully gone. */
      if (!g_subprocess_wait (self->worker, NULL, error))
        ok = FALSE;
      g_clear_object (&self->worker);
    }

  g_clear_pointer (&self->device_path, g_free);
  self->lessee_id = 0;
  return ok;
}

static void
meta_dp2_delegate_dispose (GObject *object)
{
  MetaDp2Delegate *self = META_DP2_DELEGATE (object);

  if (self->worker || self->have_lease)
    {
      g_autoptr (GError) error = NULL;
      if (!meta_dp2_delegate_stop (self, &error))
        g_warning ("Dp2Delegate: stop during dispose failed: %s",
                   error ? error->message : "(unknown)");
    }

  G_OBJECT_CLASS (meta_dp2_delegate_parent_class)->dispose (object);
}

static void
meta_dp2_delegate_init (MetaDp2Delegate *self)
{
  self->producer_fd = -1;
}

static void
meta_dp2_delegate_class_init (MetaDp2DelegateClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  object_class->dispose = meta_dp2_delegate_dispose;
}
