#pragma once

#include "meta/meta-backend.h"

void meta_screenveil_start (MetaBackend *backend);

gboolean meta_screenveil_is_ready (MetaBackend *backend);
gboolean meta_screenveil_has_active_capture (MetaBackend *backend);

gboolean meta_screenveil_should_hide_window (MetaBackend *backend,
                                             MetaWindow  *window);

gboolean meta_screenveil_allow_actor (ClutterActor *actor,
                                      gpointer      user_data);

void meta_screenveil_stream_started (MetaBackend *backend);
void meta_screenveil_stream_stopped (MetaBackend *backend);
