/* -*- mode: C; c-file-style: "gnu"; indent-tabs-mode: nil; -*- */

/*
 * Copyright (C) 2015 Red Hat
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
 * Written by:
 *     Jonas Ådahl <jadahl@gmail.com>
 */

#pragma once

#include "backends/native/meta-backend-native.h"
#include "backends/native/meta-backend-native-types.h"
#include "backends/native/meta-barrier-native.h"

struct _MetaBackendNativeClass
{
  MetaBackendClass parent_class;
};

META_EXPORT_TEST
MetaDevicePool * meta_backend_native_get_device_pool (MetaBackendNative *native);


MetaRenderDevice * meta_backend_native_take_render_device (MetaBackendNative  *backend_native,
                                                           const char         *device_path,
                                                           GError            **error);

META_EXPORT_TEST
gboolean meta_backend_native_suspend_gpu (MetaBackendNative  *backend_native,
                                          const char         *device_path,
                                          GError            **error);

META_EXPORT_TEST
gboolean meta_backend_native_resume_gpu (MetaBackendNative  *backend_native,
                                         const char         *device_path,
                                         GError            **error);

META_EXPORT_TEST
gboolean meta_backend_native_lease_connector (MetaBackendNative  *backend_native,
                                              const char         *device_path,
                                              const char         *connector_name,
                                              int                *out_fd,
                                              uint32_t           *out_lessee_id,
                                              GError            **error);

META_EXPORT_TEST
gboolean meta_backend_native_revoke_lease (MetaBackendNative  *backend_native,
                                           const char         *device_path,
                                           uint32_t            lessee_id,
                                           GError            **error);

typedef struct _MetaDp2Delegate MetaDp2Delegate;

META_EXPORT_TEST
MetaDp2Delegate * meta_backend_native_get_dp2_delegate (MetaBackendNative *backend_native);