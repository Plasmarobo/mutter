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

#pragma once

#include <glib-object.h>

#include "backends/native/meta-backend-native.h"
#include "meta/meta-backend.h"

#define META_TYPE_DP2_DELEGATE (meta_dp2_delegate_get_type ())
G_DECLARE_FINAL_TYPE (MetaDp2Delegate, meta_dp2_delegate,
                      META, DP2_DELEGATE, GObject)

META_EXPORT_TEST
MetaDp2Delegate * meta_dp2_delegate_new (MetaBackendNative *backend_native);

/*
 * Lease @connector_name on the GPU at @device_path and spawn the external DP-2
 * worker (dp2d) to drive that connector's scanout. The connector's output must
 * already be disabled (its CRTC free) — in the delegated-output mode mutter
 * excludes the connector from its monitors config, so this holds. On success
 * the worker is running with the lease fd inherited as $DP2D_LEASE_FD.
 */
META_EXPORT_TEST
gboolean meta_dp2_delegate_start (MetaDp2Delegate  *self,
                                  const char       *device_path,
                                  const char       *connector_name,
                                  GError          **error);

/*
 * Terminate the worker (SIGTERM) and revoke its lease, returning the connector
 * to mutter's control. Safe to call when not running. Must be called before
 * SuspendGPU on the leased device.
 */
META_EXPORT_TEST
gboolean meta_dp2_delegate_stop (MetaDp2Delegate  *self,
                                 GError          **error);

/* TRUE if a worker is currently running. */
META_EXPORT_TEST
gboolean meta_dp2_delegate_is_running (MetaDp2Delegate *self);

/* The DRM device path the worker currently leases, or NULL if not running. */
META_EXPORT_TEST
const char * meta_dp2_delegate_get_device_path (MetaDp2Delegate *self);
