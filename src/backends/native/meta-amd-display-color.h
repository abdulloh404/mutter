#pragma once

#include "backends/meta-monitor-manager-private.h"
#include "clutter/clutter.h"

typedef struct _MetaAmdDisplayColor MetaAmdDisplayColor;

MetaAmdDisplayColor * meta_amd_display_color_new (MetaMonitorManager *manager,
                                                  ClutterStage       *stage);
void meta_amd_display_color_free (MetaAmdDisplayColor *service);
void meta_amd_display_color_set_session_active (MetaAmdDisplayColor *service,
                                                 gboolean             active);
void meta_amd_display_color_set_suspending (MetaAmdDisplayColor *service,
                                             gboolean             suspending);
