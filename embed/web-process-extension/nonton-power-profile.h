/* -*- Mode: C; tab-width: 2; indent-tabs-mode: nil; c-basic-offset: 2 -*- */
/*
 *  This file is part of Nonton, a fork of GNOME Web.
 *
 *  This program is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation, either version 3 of the License, or
 *  (at your option) any later version.
 */

#pragma once

#include <glib.h>

G_BEGIN_DECLS

/* Makes this process's default GPowerProfileMonitor one that never reports
 * power-saver mode. Call before anything asks for the default monitor. */
void nonton_power_profile_monitor_register (void);

G_END_DECLS
