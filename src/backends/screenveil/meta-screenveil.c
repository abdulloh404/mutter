#include "config.h"

#include "backends/screenveil/meta-screenveil.h"

#include <gio/gdesktopappinfo.h>
#include <string.h>

#include "backends/screenveil/screenveil-bridge.h"
#include "core/display-private.h"
#include "core/window-private.h"
#include "meta/meta-window-actor.h"

#define ADAPTER_KEY "screenveil-adapter"
#define WINDOW_KEY "screenveil-window"
#define SHELL_CAPTURE_MARKER "screenveil-capture-hidden"
#define OVERVIEW_CAPTURE_CONSTRAINT "screenveil-overview-window"

typedef struct
{
  ScreenVeilBridge *bridge;
  GList *desktop_apps;
  GAppInfoMonitor *app_monitor;
  unsigned int active_streams;
} ScreenVeilAdapter;

typedef struct
{
  char *app_id;
  char *title;
} ScreenVeilWindow;

static ScreenVeilAdapter *
get_adapter (MetaBackend *backend)
{
  return backend ? g_object_get_data (G_OBJECT (backend), ADAPTER_KEY) : NULL;
}

static ScreenVeilBridge *
get_bridge (MetaBackend *backend)
{
  ScreenVeilAdapter *adapter = get_adapter (backend);

  return adapter ? adapter->bridge : NULL;
}

static void
free_adapter (gpointer data)
{
  ScreenVeilAdapter *adapter = data;

  screenveil_bridge_free (adapter->bridge);
  g_list_free_full (adapter->desktop_apps, g_object_unref);
  g_clear_object (&adapter->app_monitor);
  g_free (adapter);
}

static void
free_window_data (gpointer data)
{
  ScreenVeilWindow *identity = data;

  g_free (identity->app_id);
  g_free (identity->title);
  g_free (identity);
}

static char *
desktop_id (const char *value)
{
  if (!value)
    return g_strdup ("");

  if (g_str_has_suffix (value, ".desktop"))
    return g_strndup (value, strlen (value) - strlen (".desktop"));

  return g_strdup (value);
}

static const char *
lookup_desktop_id (GList      *apps,
                   const char *name)
{
  const char *folded_id = NULL;
  const char *startup_id = NULL;
  gboolean duplicate_folded = FALSE;
  gboolean duplicate_startup = FALSE;
  GList *l;
  g_autofree char *wanted = desktop_id (name);

  if (!*wanted)
    return NULL;

  for (l = apps; l; l = l->next)
    {
      GAppInfo *app_info = l->data;
      const char *id = g_app_info_get_id (app_info);
      g_autofree char *base = desktop_id (id);
      const char *wm_class;

      if (!*base)
        continue;
      if (g_str_equal (wanted, base))
        return id;
      if (g_ascii_strcasecmp (wanted, base) == 0)
        {
          duplicate_folded |= folded_id != NULL;
          folded_id = id;
        }
      if (!G_IS_DESKTOP_APP_INFO (app_info))
        continue;

      wm_class = g_desktop_app_info_get_startup_wm_class (G_DESKTOP_APP_INFO (app_info));
      if (wm_class && g_ascii_strcasecmp (name, wm_class) == 0)
        {
          duplicate_startup |= startup_id != NULL;
          startup_id = id;
        }
    }

  if (folded_id && !duplicate_folded)
    return folded_id;

  return duplicate_startup ? NULL : startup_id;
}

static char *
window_app_id (ScreenVeilAdapter *adapter,
               MetaWindow        *window)
{
  const char *wm_class = meta_window_get_wm_class (window);
  const char *gtk_id = meta_window_get_gtk_application_id (window);
  const char *wm_instance = meta_window_get_wm_class_instance (window);
  const char *candidates[] = { wm_class, wm_instance };
  g_autofree char *app_id = NULL;
  size_t i;

  /* xdg_toplevel.set_app_id เก็บ App ID ไว้ใน wm_class ใน Mutter 42.9 */
  if (meta_window_get_client_type (window) == META_WINDOW_CLIENT_TYPE_WAYLAND)
    {
      app_id = desktop_id (wm_class && *wm_class ? wm_class : gtk_id);
      return g_utf8_make_valid (app_id, -1);
    }

  /* ให้ instance มาก่อน class ตาม XWayland fallback เพื่อแยก PWA ออกจากเบราว์เซอร์ */
  app_id = desktop_id (lookup_desktop_id (adapter->desktop_apps, wm_instance));
  if (!*app_id)
    {
      g_free (app_id);
      app_id = desktop_id (lookup_desktop_id (adapter->desktop_apps, wm_class));
    }
  if (*app_id)
    return g_utf8_make_valid (app_id, -1);

  for (i = 0; i < G_N_ELEMENTS (candidates); i++)
    {
      g_autofree char *id = desktop_id (candidates[i]);

      if (*id &&
          strspn (id, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-") ==
          strlen (id))
        return g_ascii_strdown (id, -1);
    }

  g_free (app_id);
  app_id = desktop_id (gtk_id);
  return g_utf8_make_valid (app_id, -1);
}

static void
queue_capture_redraw (gpointer data)
{
  MetaBackend *backend = data;
  ScreenVeilAdapter *adapter = get_adapter (backend);
  MetaDisplay *display;
  ClutterActor *stage;

  if (!adapter || adapter->active_streams == 0)
    return;

  display = meta_get_display ();
  stage = meta_backend_get_stage (backend);
  if (stage && display && !display->closing)
    clutter_actor_queue_redraw (stage);
}

static void
update_window (MetaBackend *backend,
               MetaWindow  *window)
{
  ScreenVeilAdapter *adapter = get_adapter (backend);
  ScreenVeilWindow *identity;
  const char *title;

  if (!adapter || window->unmanaging)
    return;

  identity = g_new0 (ScreenVeilWindow, 1);
  identity->app_id = window_app_id (adapter, window);
  title = meta_window_get_title (window);
  identity->title = g_utf8_make_valid (title ? title : "", -1);
  g_object_set_data_full (G_OBJECT (window), WINDOW_KEY, identity, free_window_data);
}

static void
window_title_changed (MetaWindow  *window,
                      GParamSpec  *pspec,
                      MetaBackend *backend)
{
  ScreenVeilWindow *identity = g_object_get_data (G_OBJECT (window), WINDOW_KEY);
  const char *title = meta_window_get_title (window);
  gboolean capturing;
  gboolean was_hidden;

  (void) pspec;
  if (!identity || window->unmanaging ||
      g_strcmp0 (identity->title, title ? title : "") == 0)
    return;

  /* ชื่อหน้าต่างเปลี่ยนได้บ่อยโดยไม่เปลี่ยน App ID หรือผลของกฎ */
  capturing = meta_screenveil_has_active_capture (backend);
  was_hidden = capturing && meta_screenveil_should_hide_window (backend, window);
  g_free (identity->title);
  identity->title = g_utf8_make_valid (title ? title : "", -1);
  if (capturing && was_hidden != meta_screenveil_should_hide_window (backend, window))
    queue_capture_redraw (backend);
}

static void
window_metadata_changed (MetaWindow  *window,
                         GParamSpec  *pspec,
                         MetaBackend *backend)
{
  (void) pspec;
  update_window (backend, window);
  queue_capture_redraw (backend);
}

static void
window_unmanaged (MetaWindow *window,
                  MetaBackend *backend)
{
  ScreenVeilBridge *bridge = get_bridge (backend);

  if (bridge)
    screenveil_bridge_forget_window (bridge, window->stamp);
  queue_capture_redraw (backend);
}

static void
watch_window (MetaBackend *backend,
              MetaWindow  *window)
{
  update_window (backend, window);
  g_signal_connect_object (window, "notify::title",
                           G_CALLBACK (window_title_changed), backend, 0);
  g_signal_connect_object (window, "notify::wm-class",
                           G_CALLBACK (window_metadata_changed), backend, 0);
  g_signal_connect_object (window, "notify::gtk-application-id",
                           G_CALLBACK (window_metadata_changed), backend, 0);
  g_signal_connect_object (window, "unmanaged",
                           G_CALLBACK (window_unmanaged), backend, 0);
}

static void
window_created (MetaDisplay *display,
                MetaWindow  *window,
                MetaBackend *backend)
{
  (void) display;
  watch_window (backend, window);
  queue_capture_redraw (backend);
}

static void
app_info_changed (GAppInfoMonitor *monitor,
                  MetaBackend     *backend)
{
  ScreenVeilAdapter *adapter = get_adapter (backend);
  MetaDisplay *display = meta_get_display ();
  g_autoptr (GSList) windows = NULL;
  GSList *l;

  (void) monitor;
  if (!adapter || !display || display->closing)
    return;

  g_list_free_full (adapter->desktop_apps, g_object_unref);
  adapter->desktop_apps = g_app_info_get_all ();
  windows = meta_display_list_windows (display, META_LIST_INCLUDE_OVERRIDE_REDIRECT);
  for (l = windows; l; l = l->next)
    update_window (backend, l->data);
  queue_capture_redraw (backend);
}

static GVariant *
list_windows (gpointer data)
{
  MetaDisplay *display = meta_get_display ();
  g_autoptr (GSList) windows = NULL;
  GVariantBuilder builder;
  GSList *l;

  (void) data;
  g_variant_builder_init (&builder, G_VARIANT_TYPE ("a(tuss)"));
  if (display && !display->closing)
    windows = meta_display_list_windows (display, META_LIST_DEFAULT);

  for (l = windows; l; l = l->next)
    {
      MetaWindow *window = l->data;
      ScreenVeilWindow *identity = g_object_get_data (G_OBJECT (window), WINDOW_KEY);
      MetaWindowType window_type = meta_window_get_window_type (window);

      /* Dialog ที่ตามหน้าต่างหลักรับกฎจากหน้าต่างหลักในการวาดภาพแชร์ */
      if (!identity || !*identity->app_id || meta_window_get_transient_for (window))
        continue;
      if (window_type != META_WINDOW_NORMAL &&
          window_type != META_WINDOW_DIALOG &&
          window_type != META_WINDOW_MODAL_DIALOG &&
          window_type != META_WINDOW_UTILITY)
        continue;
      g_variant_builder_add (&builder, "(tuss)", window->stamp,
                             meta_window_get_stable_sequence (window),
                             identity->app_id, identity->title);
    }

  return g_variant_builder_end (&builder);
}

void
meta_screenveil_start (MetaBackend *backend)
{
  ScreenVeilAdapter *adapter;
  MetaDisplay *display = meta_get_display ();
  g_autoptr (GSList) windows = NULL;
  GSList *l;

  if (get_adapter (backend))
    return;
  g_return_if_fail (display && !display->closing);

  adapter = g_new0 (ScreenVeilAdapter, 1);
  adapter->desktop_apps = g_app_info_get_all ();
  adapter->app_monitor = g_app_info_monitor_get ();
  g_object_set_data_full (G_OBJECT (backend), ADAPTER_KEY, adapter, free_adapter);

  windows = meta_display_list_windows (display, META_LIST_INCLUDE_OVERRIDE_REDIRECT);
  for (l = windows; l; l = l->next)
    watch_window (backend, l->data);
  g_signal_connect_object (display, "window-created",
                           G_CALLBACK (window_created), backend, 0);
  g_signal_connect_object (adapter->app_monitor, "changed",
                           G_CALLBACK (app_info_changed), backend, 0);

  adapter->bridge = screenveil_bridge_new (list_windows, queue_capture_redraw, backend);
}

gboolean
meta_screenveil_is_ready (MetaBackend *backend)
{
  return screenveil_bridge_is_ready (get_bridge (backend));
}

gboolean
meta_screenveil_has_active_capture (MetaBackend *backend)
{
  ScreenVeilAdapter *adapter = get_adapter (backend);

  return adapter &&
         adapter->active_streams > 0 &&
         screenveil_bridge_is_ready (adapter->bridge);
}

gboolean
meta_screenveil_should_hide_window (MetaBackend *backend,
                                    MetaWindow  *window)
{
  ScreenVeilBridge *bridge = get_bridge (backend);
  MetaWindow *parent;
  gboolean identified = FALSE;
  guint depth = 0;

  if (!window || !screenveil_bridge_is_ready (bridge))
    return TRUE;

  parent = meta_window_get_transient_for (window);
  /* เมนู X11 ที่ไม่มี parent อาจมีเนื้อหาจากหน้าต่างที่ซ่อนอยู่ */
  if (!parent && meta_window_is_override_redirect (window))
    return TRUE;

  for (; window && depth < 64; window = parent, depth++)
    {
      ScreenVeilWindow *identity = g_object_get_data (G_OBJECT (window), WINDOW_KEY);

      /* อย่าเปิดเผยเฟรมจาก actor ที่ยังทำ close animation หลัง unmanage */
      if (window->unmanaging || !identity)
        return TRUE;
      identified |= *identity->app_id != '\0';
      if (screenveil_bridge_should_hide (bridge, window->stamp,
                                        identity->app_id, identity->title))
        return TRUE;

      parent = meta_window_get_transient_for (window);
    }

  /* รอ App ID ก่อนแสดง และข้าม chain ที่อาจมีวงจร */
  return !identified || window != NULL;
}

gboolean
meta_screenveil_allow_actor (ClutterActor *actor,
                             gpointer      user_data)
{
  MetaBackend *backend = user_data;

  for (; actor; actor = clutter_actor_get_parent (actor))
    {
      ClutterConstraint *preview;

      /* GNOME Shell ทำเครื่องหมายเฉพาะไอคอนที่ต้องข้ามในเฟรมแชร์ */
      if (clutter_actor_get_effect (actor, SHELL_CAPTURE_MARKER))
        return FALSE;

      if (META_IS_WINDOW_ACTOR (actor) &&
          meta_screenveil_should_hide_window (
            backend, meta_window_actor_get_meta_window (META_WINDOW_ACTOR (actor))))
        return FALSE;

      /* เชื่อม Overview กับหน้าต่างจริงเพื่อใช้กฎชุดเดียวกันทุกเฟรม */
      preview = clutter_actor_get_constraint (actor, OVERVIEW_CAPTURE_CONSTRAINT);
      if (CLUTTER_IS_BIND_CONSTRAINT (preview))
        {
          ClutterActor *source =
            clutter_bind_constraint_get_source (CLUTTER_BIND_CONSTRAINT (preview));

          if (!META_IS_WINDOW_ACTOR (source) ||
              meta_screenveil_should_hide_window (
                backend, meta_window_actor_get_meta_window (META_WINDOW_ACTOR (source))))
            return FALSE;
        }
    }

  return TRUE;
}

void
meta_screenveil_stream_started (MetaBackend *backend)
{
  ScreenVeilAdapter *adapter = get_adapter (backend);

  if (adapter && adapter->bridge)
    {
      adapter->active_streams++;
      screenveil_bridge_stream_started (adapter->bridge);
    }
}

void
meta_screenveil_stream_stopped (MetaBackend *backend)
{
  ScreenVeilAdapter *adapter = get_adapter (backend);

  if (adapter && adapter->bridge && adapter->active_streams > 0)
    {
      adapter->active_streams--;
      screenveil_bridge_stream_stopped (adapter->bridge);
    }
}
