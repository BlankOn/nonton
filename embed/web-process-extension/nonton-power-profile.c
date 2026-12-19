/* -*- Mode: C; tab-width: 2; indent-tabs-mode: nil; c-basic-offset: 2 -*- */
/*
 *  Nonton: keep videos playing when the computer is in power-saver mode.
 *
 *  This file is part of Nonton, a fork of GNOME Web.
 *
 *  This program is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation, either version 3 of the License, or
 *  (at your option) any later version.
 *
 *  WebKit treats the desktop's "Power Saver" profile as low power mode, and
 *  in low power mode it refuses to start any video without a click, muted or
 *  not ("Video low power mode restriction"). Laptops switch to Power Saver
 *  on their own when the battery runs low, and then Nonton's videos never
 *  start: the YouTube player stays black.
 *
 *  WebKit reads the mode in the web process through GLib's
 *  GPowerProfileMonitor. This registers a monitor that never reports
 *  power-saver mode, with a higher priority than GLib's own, so it becomes
 *  the default in Nonton's web processes only. The system profile is left
 *  alone.
 */

#include "config.h"
#include "nonton-power-profile.h"

#include <gio/gio.h>

#define NONTON_TYPE_POWER_PROFILE_MONITOR (nonton_power_profile_monitor_get_type ())
G_DECLARE_FINAL_TYPE (NontonPowerProfileMonitor, nonton_power_profile_monitor, NONTON, POWER_PROFILE_MONITOR, GObject)

struct _NontonPowerProfileMonitor {
  GObject parent_instance;
};

enum {
  PROP_0,
  PROP_POWER_SAVER_ENABLED,
};

static void nonton_power_profile_monitor_iface_init (GPowerProfileMonitorInterface *iface);
static void nonton_power_profile_monitor_initable_iface_init (GInitableIface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE (NontonPowerProfileMonitor, nonton_power_profile_monitor, G_TYPE_OBJECT,
                               G_IMPLEMENT_INTERFACE (G_TYPE_INITABLE,
                                                      nonton_power_profile_monitor_initable_iface_init)
                               G_IMPLEMENT_INTERFACE (G_TYPE_POWER_PROFILE_MONITOR,
                                                      nonton_power_profile_monitor_iface_init))

static void
nonton_power_profile_monitor_get_property (GObject    *object,
                                           guint       prop_id,
                                           GValue     *value,
                                           GParamSpec *pspec)
{
  switch (prop_id) {
    case PROP_POWER_SAVER_ENABLED:
      g_value_set_boolean (value, FALSE);
      break;
    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
  }
}

static gboolean
nonton_power_profile_monitor_initable_init (GInitable     *initable,
                                            GCancellable  *cancellable,
                                            GError       **error)
{
  return TRUE;
}

static void
nonton_power_profile_monitor_init (NontonPowerProfileMonitor *self)
{
}

static void
nonton_power_profile_monitor_class_init (NontonPowerProfileMonitorClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  object_class->get_property = nonton_power_profile_monitor_get_property;
  g_object_class_override_property (object_class, PROP_POWER_SAVER_ENABLED, "power-saver-enabled");
}

static void
nonton_power_profile_monitor_iface_init (GPowerProfileMonitorInterface *iface)
{
}

static void
nonton_power_profile_monitor_initable_iface_init (GInitableIface *iface)
{
  iface->init = nonton_power_profile_monitor_initable_init;
}

void
nonton_power_profile_monitor_register (void)
{
  /* Registering returns the existing extension point if GIO already made
   * it, and GIO's own monitors (priority 30 and 40) are added to it later
   * otherwise. The highest priority wins when the default is first asked
   * for. */
  g_io_extension_point_register (G_POWER_PROFILE_MONITOR_EXTENSION_POINT_NAME);
  g_io_extension_point_implement (G_POWER_PROFILE_MONITOR_EXTENSION_POINT_NAME,
                                  NONTON_TYPE_POWER_PROFILE_MONITOR,
                                  "nonton-never-power-saver",
                                  1000);
}
