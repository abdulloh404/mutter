/* SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include <glib.h>

#include "backends/meta-monitor.h"

gboolean meta_amd_color_kms_is_supported (MetaMonitor  *monitor,
                                          GError      **error);

gboolean meta_amd_color_kms_set (MetaMonitor  *monitor,
                                 double        saturation,
                                 GError      **error);
