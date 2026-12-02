#include "config.h"

#include "backends/native/meta-amd-display-color.h"

#include <gio/gio.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "backends/meta-logical-monitor.h"
#include "backends/meta-monitor.h"
#include "backends/meta-output.h"
#include "backends/meta-renderer-view.h"
#include "backends/native/meta-amd-color-kms.h"
#include "backends/native/meta-gpu-kms.h"
#include "backends/native/meta-kms-device.h"

#define COLOR_INTERFACE "io.github.abdulloh404.AmdDriverUbuntu.DisplayColor1"
#define COLOR_PATH "/io/github/abdulloh404/AmdDriverUbuntu/DisplayColor1"
#define PREF_GROUP "Saturation"
#define DEFAULT_SATURATION 100.0
#define MIN_SATURATION 0.0
#define MAX_SATURATION 150.0
#define PREVIEW_SECONDS 15
#define PROBE_RETRIES 5
#define PROBE_RETRY_MS 150

static const char color_introspection[] =
  "<node><interface name='" COLOR_INTERFACE "'>"
  " <method name='ListMonitors'><arg name='monitors' type='a(ssbdddds)' direction='out'/></method>"
  " <method name='Preview'>"
  "  <arg name='monitor' type='s' direction='in'/>"
  "  <arg name='saturation' type='d' direction='in'/>"
  "  <arg name='token' type='u' direction='out'/>"
  "  <arg name='timeout_seconds' type='u' direction='out'/>"
  " </method>"
  " <method name='Confirm'><arg name='token' type='u' direction='in'/></method>"
  " <method name='Cancel'><arg name='token' type='u' direction='in'/></method>"
  " <method name='Reset'><arg name='monitor' type='s' direction='in'/></method>"
  " <signal name='Changed'/>"
  "</interface></node>";

typedef struct
{
  MetaAmdDisplayColor *service;
  MetaMonitor *monitor;
  char *id;
  char *label;
  char *identity;
  char *reason;
  gboolean available;
  gboolean needs_probe;
  gboolean presented;
  unsigned int probe_retries;
  double effective;
  double confirmed;
  char *owner;
  double previous;
  guint token;
  guint timeout_id;
  gint64 deadline;
} DisplayColorMonitor;

struct _MetaAmdDisplayColor
{
  MetaMonitorManager *manager;
  ClutterStage *stage;
  GPtrArray *monitors;
  GDBusNodeInfo *introspection;
  GDBusConnection *connection;
  char *preferences_path;
  guint bus_owner_id;
  guint object_id;
  guint peer_watch_id;
  guint probe_source_id;
  gulong monitor_signal_id;
  gulong power_signal_id;
  gulong presented_signal_id;
  gboolean owns_name;
  gboolean session_active;
  gboolean suspending;
  gboolean degraded;
};

static gboolean
valid_saturation (double saturation)
{
  return isfinite (saturation) &&
         saturation >= MIN_SATURATION && saturation <= MAX_SATURATION;
}

static gboolean
can_access_display (MetaAmdDisplayColor *service)
{
  return service->session_active && !service->suspending &&
         meta_monitor_manager_get_power_save_mode (service->manager) ==
           META_POWER_SAVE_ON;
}

static void
emit_changed (MetaAmdDisplayColor *service)
{
  if (service->owns_name)
    g_dbus_connection_emit_signal (service->connection, NULL, COLOR_PATH,
                                   COLOR_INTERFACE, "Changed", NULL, NULL);
}

static void
clear_preview (DisplayColorMonitor *entry)
{
  g_clear_handle_id (&entry->timeout_id, g_source_remove);
  g_clear_pointer (&entry->owner, g_free);
  entry->token = 0;
}

static void
display_color_monitor_free (DisplayColorMonitor *entry)
{
  clear_preview (entry);
  g_free (entry->id);
  g_free (entry->label);
  g_free (entry->identity);
  g_free (entry->reason);
  g_free (entry);
}

static GKeyFile *
load_preferences (MetaAmdDisplayColor  *service,
                  GError              **error)
{
  g_autoptr (GKeyFile) preferences = g_key_file_new ();
  g_autoptr (GError) local_error = NULL;

  if (!g_key_file_load_from_file (preferences, service->preferences_path,
                                  G_KEY_FILE_KEEP_COMMENTS, &local_error) &&
      !g_error_matches (local_error, G_FILE_ERROR, G_FILE_ERROR_NOENT))
    {
      g_propagate_error (error, g_steal_pointer (&local_error));
      return NULL;
    }

  return g_steal_pointer (&preferences);
}

static double
read_saved_value (GKeyFile  *preferences,
                  const char *identity)
{
  g_autoptr (GError) error = NULL;
  double saturation;

  if (!identity || !preferences)
    return DEFAULT_SATURATION;

  saturation = g_key_file_get_double (preferences, PREF_GROUP, identity,
                                      &error);
  if (error || !valid_saturation (saturation))
    return DEFAULT_SATURATION;

  return saturation;
}

static gboolean
save_preference (DisplayColorMonitor  *entry,
                 double               saturation,
                 GError             **error)
{
  MetaAmdDisplayColor *service = entry->service;
  g_autoptr (GKeyFile) preferences = NULL;
  g_autofree char *directory = NULL;
  g_autofree char *data = NULL;
  gsize length;

  if (!entry->identity)
    return TRUE;

  preferences = load_preferences (service, error);
  if (!preferences)
    return FALSE;

  if (saturation == DEFAULT_SATURATION)
    {
      if (!g_key_file_remove_key (preferences, PREF_GROUP, entry->identity, NULL))
        return TRUE;
    }
  else
    {
      g_key_file_set_double (preferences, PREF_GROUP, entry->identity,
                             saturation);
    }

  directory = g_path_get_dirname (service->preferences_path);
  if (g_mkdir_with_parents (directory, 0700) != 0)
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                           "Could not create the display color settings directory");
      return FALSE;
    }

  data = g_key_file_to_data (preferences, &length, NULL);
  return g_file_set_contents_full (service->preferences_path, data, length,
                                   G_FILE_SET_CONTENTS_CONSISTENT |
                                   G_FILE_SET_CONTENTS_DURABLE,
                                   0600, error);
}

static char *
monitor_gpu_path (MetaMonitor *monitor)
{
  MetaOutput *output = meta_monitor_get_main_output (monitor);
  MetaGpu *gpu = meta_output_get_gpu (output);
  MetaKmsDevice *device;
  const char *device_path;
  const char *card;
  g_autofree char *sysfs_link = NULL;
  g_autofree char *hardware_path = NULL;

  if (!META_IS_GPU_KMS (gpu))
    return NULL;

  device = meta_gpu_kms_get_kms_device (META_GPU_KMS (gpu));
  device_path = meta_kms_device_get_path (device);
  if (!device_path || !g_str_has_prefix (device_path, "/dev/dri/card"))
    return NULL;

  card = device_path + strlen ("/dev/dri/");
  if (!card[4] || card[4 + strspn (card + 4, "0123456789")])
    return NULL;

  // ใช้ hardware path ที่ resolve แล้ว เพราะเลข card อาจเปลี่ยนเมื่อเปิดเครื่องใหม่
  sysfs_link = g_build_filename ("/sys/class/drm", card, "device", NULL);
  hardware_path = realpath (sysfs_link, NULL);
  if (!hardware_path || !g_str_has_prefix (hardware_path, "/sys/devices/") ||
      g_str_has_prefix (hardware_path, "/sys/devices/virtual/"))
    return NULL;

  return g_steal_pointer (&hardware_path);
}

static char *
monitor_identity (MetaMonitor *monitor,
                  GList       *monitors)
{
  MetaMonitorSpec *spec = meta_monitor_get_spec (monitor);
  const char *connector = meta_monitor_get_connector (monitor);
  g_autoptr (GVariant) identity_tuple = NULL;
  g_autofree char *gpu_path = NULL;
  g_autofree char *identity_string = NULL;
  g_autofree char *identity_hash = NULL;
  GList *l;

  if (!connector || !connector[0] || g_str_equal (connector, "unknown") ||
      !spec->vendor || !spec->vendor[0] || !spec->product || !spec->product[0] ||
      !spec->serial || !spec->serial[0] ||
      g_str_equal (spec->vendor, "unknown") ||
      g_str_equal (spec->product, "unknown") ||
      g_str_equal (spec->serial, "unknown") ||
      strspn (spec->serial, "0 ") == strlen (spec->serial) ||
      g_str_equal (spec->serial, "0x00000000"))
    return NULL;

  for (l = monitors; l; l = l->next)
    {
      MetaMonitor *other = l->data;
      MetaMonitorSpec *other_spec = meta_monitor_get_spec (other);

      if (other != monitor &&
          g_strcmp0 (spec->vendor, other_spec->vendor) == 0 &&
          g_strcmp0 (spec->product, other_spec->product) == 0 &&
          g_strcmp0 (spec->serial, other_spec->serial) == 0)
        return NULL;
    }

  gpu_path = monitor_gpu_path (monitor);
  if (!gpu_path)
    return NULL;

  identity_tuple = g_variant_ref_sink (g_variant_new ("(sssss)", spec->vendor,
                                                      spec->product, spec->serial,
                                                      gpu_path, connector));
  identity_string = g_variant_print (identity_tuple, TRUE);
  identity_hash = g_compute_checksum_for_string (G_CHECKSUM_SHA256, identity_string, -1);
  return g_strconcat ("v2-", identity_hash, NULL);
}

static void
set_monitor_status (DisplayColorMonitor *entry,
                    gboolean             available,
                    const char          *reason)
{
  entry->available = available;
  g_free (entry->reason);
  entry->reason = g_strdup (reason);
}

static const char *
get_session_status (MetaAmdDisplayColor *service)
{
  if (service->degraded)
    return "Display color recovery is required. Restart the GNOME session.";

  if (!service->session_active || service->suspending)
    return "The GNOME session is inactive.";

  if (!can_access_display (service))
    return "The displays are in power saving mode.";

  return NULL;
}

static void
schedule_probe (MetaAmdDisplayColor *service,
                guint                delay_ms);

static gboolean
probe_monitors (gpointer data)
{
  MetaAmdDisplayColor *service = data;
  gboolean changed = FALSE;
  gboolean retry = FALSE;
  guint i;

  service->probe_source_id = 0;

  if (!service->owns_name || get_session_status (service))
    return G_SOURCE_REMOVE;

  for (i = 0; i < service->monitors->len; i++)
    {
      DisplayColorMonitor *entry = g_ptr_array_index (service->monitors, i);
      g_autoptr (GError) error = NULL;

      if (!entry->needs_probe || !entry->presented)
        continue;

      if (!meta_amd_color_kms_is_supported (entry->monitor, &error) ||
          !meta_amd_color_kms_set (entry->monitor, entry->confirmed, &error))
        {
          if ((g_error_matches (error, G_IO_ERROR, G_IO_ERROR_BUSY) ||
               g_error_matches (error, G_IO_ERROR, G_IO_ERROR_NOT_CONNECTED)) &&
              entry->probe_retries++ < PROBE_RETRIES)
            {
              retry = TRUE;
              continue;
            }

          if (entry->confirmed != DEFAULT_SATURATION &&
              meta_amd_color_kms_set (entry->monitor, DEFAULT_SATURATION, NULL))
            set_monitor_status (entry, TRUE,
                                "Saved saturation could not be reapplied. Default color is active.");
          else
            set_monitor_status (entry, FALSE,
                                error ? error->message : "The display does not support saturation.");
        }
      else
        {
          entry->effective = entry->confirmed;
          set_monitor_status (entry, TRUE,
                              entry->identity ? "" : "Confirmed settings apply only to this display configuration.");
        }

      entry->needs_probe = FALSE;
      changed = TRUE;
    }

  if (changed)
    emit_changed (service);
  if (retry)
    schedule_probe (service, PROBE_RETRY_MS);

  return G_SOURCE_REMOVE;
}

static void
schedule_probe (MetaAmdDisplayColor *service,
                guint                delay_ms)
{
  if (service->probe_source_id || !service->owns_name ||
      get_session_status (service))
    return;

  if (delay_ms)
    service->probe_source_id = g_timeout_add (delay_ms, probe_monitors, service);
  else
    service->probe_source_id = g_idle_add (probe_monitors, service);
}

static void
rebuild_monitors (MetaAmdDisplayColor *service,
                  gboolean             wait_for_frame)
{
  g_autoptr (GError) error = NULL;
  g_autoptr (GKeyFile) preferences = NULL;
  g_autofree char *generation = g_uuid_string_random ();
  GList *monitors;
  GList *l;

  g_clear_handle_id (&service->probe_source_id, g_source_remove);
  g_ptr_array_set_size (service->monitors, 0);

  preferences = load_preferences (service, &error);
  if (error)
    g_warning ("Could not read AMD display color settings: %s", error->message);

  monitors = meta_monitor_manager_get_monitors (service->manager);
  for (l = monitors; l; l = l->next)
    {
      MetaMonitor *monitor = l->data;
      MetaLogicalMonitor *logical_monitor;
      DisplayColorMonitor *entry;

      if (!meta_monitor_is_active (monitor))
        continue;

      entry = g_new0 (DisplayColorMonitor, 1);
      entry->service = service;
      entry->monitor = monitor;
      entry->id = g_strdup_printf ("%s:%u", generation, service->monitors->len);
      entry->label = g_strdup_printf ("%s (%s)",
                                      meta_monitor_get_display_name (monitor),
                                      meta_monitor_get_connector (monitor));
      entry->identity = monitor_identity (monitor, monitors);
      entry->confirmed = read_saved_value (preferences, entry->identity);
      entry->effective = DEFAULT_SATURATION;
      entry->presented = !wait_for_frame;

      logical_monitor = meta_monitor_get_logical_monitor (monitor);
      if (!logical_monitor ||
          g_list_length (meta_logical_monitor_get_monitors (logical_monitor)) != 1 ||
          g_list_length (meta_monitor_get_outputs (monitor)) != 1)
        set_monitor_status (entry, FALSE,
                            "Mirrored or tiled monitors are unsupported.");
      else
        {
          entry->needs_probe = TRUE;
          set_monitor_status (entry, FALSE, "Waiting for the display to be ready.");
        }

      g_ptr_array_add (service->monitors, entry);
    }

  schedule_probe (service, 0);
  emit_changed (service);
}

static void
on_configuration_changed (MetaMonitorManager *manager,
                          MetaAmdDisplayColor *service)
{
  rebuild_monitors (service, TRUE);
}

static void
on_stage_presented (ClutterStage        *stage,
                    ClutterStageView    *view,
                    ClutterFrameInfo    *frame_info,
                    MetaAmdDisplayColor *service)
{
  MetaCrtc *crtc;
  guint i;

  if (!META_IS_RENDERER_VIEW (view) || get_session_status (service))
    return;

  crtc = meta_renderer_view_get_crtc (META_RENDERER_VIEW (view));
  if (!crtc)
    return;

  for (i = 0; i < service->monitors->len; i++)
    {
      DisplayColorMonitor *entry = g_ptr_array_index (service->monitors, i);
      MetaOutput *output;

      if (!entry->needs_probe || entry->presented)
        continue;

      output = meta_monitor_get_main_output (entry->monitor);
      if (output && meta_output_get_assigned_crtc (output) == crtc)
        {
          entry->presented = TRUE;
          schedule_probe (service, 0);
        }
    }
}

static DisplayColorMonitor *
find_monitor (MetaAmdDisplayColor *service,
              const char          *id)
{
  guint i;

  for (i = 0; i < service->monitors->len; i++)
    {
      DisplayColorMonitor *entry = g_ptr_array_index (service->monitors, i);

      if (g_str_equal (entry->id, id))
        return entry;
    }

  return NULL;
}

static DisplayColorMonitor *
find_preview (MetaAmdDisplayColor *service,
              guint                token)
{
  guint i;

  if (!token)
    return NULL;

  for (i = 0; i < service->monitors->len; i++)
    {
      DisplayColorMonitor *entry = g_ptr_array_index (service->monitors, i);

      if (entry->token == token)
        return entry;
    }

  return NULL;
}

static gboolean
is_kms_access_unavailable (const GError *error)
{
  return g_error_matches (error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED) ||
         g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CLOSED) ||
         g_error_matches (error, G_IO_ERROR, G_IO_ERROR_NOT_CONNECTED) ||
         g_error_matches (error, G_IO_ERROR, G_IO_ERROR_BUSY);
}

static void
restore_baseline (MetaAmdDisplayColor *service,
                  gboolean             pausing)
{
  guint i;

  for (i = 0; i < service->monitors->len; i++)
    {
      DisplayColorMonitor *entry = g_ptr_array_index (service->monitors, i);
      g_autoptr (GError) error = NULL;

      clear_preview (entry);
      if (entry->effective == DEFAULT_SATURATION || !can_access_display (service))
        continue;

      if (meta_amd_color_kms_set (entry->monitor, DEFAULT_SATURATION, &error))
        entry->effective = DEFAULT_SATURATION;
      else if (!pausing || !is_kms_access_unavailable (error))
        {
          service->degraded = TRUE;
          g_warning ("Could not restore AMD display color baseline: %s", error->message);
        }
    }
}

static gboolean
restore_value (DisplayColorMonitor  *entry,
               double               saturation,
               GError             **error)
{
  if (meta_amd_color_kms_set (entry->monitor, saturation, error))
    {
      entry->effective = saturation;
      return TRUE;
    }

  entry->service->degraded = TRUE;
  restore_baseline (entry->service, FALSE);
  return FALSE;
}

static gboolean
cancel_preview (DisplayColorMonitor  *entry,
                GError             **error)
{
  clear_preview (entry);
  return restore_value (entry, entry->previous, error);
}

static gboolean
on_preview_timeout (gpointer data)
{
  DisplayColorMonitor *entry = data;
  g_autoptr (GError) error = NULL;

  entry->timeout_id = 0;
  if (!cancel_preview (entry, &error))
    g_warning ("Could not roll back AMD display color preview: %s", error->message);
  emit_changed (entry->service);
  return G_SOURCE_REMOVE;
}

static void
return_error (GDBusMethodInvocation *invocation,
              const char            *type,
              const char            *message)
{
  g_autofree char *name = g_strdup_printf (COLOR_INTERFACE ".Error.%s", type);

  g_dbus_method_invocation_return_dbus_error (invocation, name, message);
}

static void
handle_list (MetaAmdDisplayColor    *service,
             GDBusMethodInvocation *invocation)
{
  GVariantBuilder builder;
  const char *session_status = get_session_status (service);
  guint i;

  g_variant_builder_init (&builder, G_VARIANT_TYPE ("a(ssbdddds)"));
  for (i = 0; i < service->monitors->len; i++)
    {
      DisplayColorMonitor *entry = g_ptr_array_index (service->monitors, i);

      g_variant_builder_add (&builder, "(ssbdddds)", entry->id, entry->label,
                             entry->available && !session_status,
                             MIN_SATURATION, MAX_SATURATION,
                             entry->effective, entry->confirmed,
                             session_status ? session_status : entry->reason);
    }

  g_dbus_method_invocation_return_value (invocation,
                                         g_variant_new ("(a(ssbdddds))", &builder));
}

static void
handle_preview (DisplayColorMonitor   *entry,
                const char            *sender,
                double                 saturation,
                GDBusMethodInvocation *invocation)
{
  g_autoptr (GError) error = NULL;
  guint token;

  if (!meta_amd_color_kms_set (entry->monitor, saturation, &error))
    {
      return_error (invocation, "ApplyFailed", error->message);
      return;
    }

  do
    token = g_random_int ();
  while (!token || find_preview (entry->service, token));

  entry->owner = g_strdup (sender);
  entry->token = token;
  entry->previous = entry->effective;
  entry->effective = saturation;
  entry->deadline = g_get_monotonic_time () + PREVIEW_SECONDS * G_USEC_PER_SEC;
  entry->timeout_id = g_timeout_add (PREVIEW_SECONDS * 1000,
                                    on_preview_timeout, entry);
  g_dbus_method_invocation_return_value (invocation,
                                         g_variant_new ("(uu)", token,
                                                        (guint) PREVIEW_SECONDS));
  emit_changed (entry->service);
}

static void
handle_confirm (DisplayColorMonitor   *entry,
                GDBusMethodInvocation *invocation)
{
  g_autoptr (GError) error = NULL;

  if (!save_preference (entry, entry->effective, &error))
    {
      return_error (invocation, "PersistenceFailed", error->message);
      return;
    }

  entry->confirmed = entry->effective;
  set_monitor_status (entry, TRUE, entry->identity ? "" :
                      "Confirmed settings apply only to this display configuration.");
  clear_preview (entry);
  g_dbus_method_invocation_return_value (invocation, NULL);
  emit_changed (entry->service);
}

static void
handle_reset (DisplayColorMonitor   *entry,
              GDBusMethodInvocation *invocation)
{
  g_autoptr (GError) error = NULL;
  double previous = entry->effective;

  if (!meta_amd_color_kms_set (entry->monitor, DEFAULT_SATURATION, &error))
    {
      return_error (invocation, "ApplyFailed", error->message);
      return;
    }

  entry->effective = DEFAULT_SATURATION;
  if (!save_preference (entry, DEFAULT_SATURATION, &error))
    {
      g_autoptr (GError) restore_error = NULL;

      if (restore_value (entry, previous, &restore_error))
        return_error (invocation, "PersistenceFailed", error->message);
      else
        return_error (invocation, "RecoveryRequired", restore_error->message);

      emit_changed (entry->service);
      return;
    }

  entry->confirmed = DEFAULT_SATURATION;
  set_monitor_status (entry, TRUE, entry->identity ? "" :
                      "Confirmed settings apply only to this display configuration.");
  g_dbus_method_invocation_return_value (invocation, NULL);
  emit_changed (entry->service);
}

static void
on_method_call (GDBusConnection       *connection,
                const char            *sender,
                const char            *object_path,
                const char            *interface_name,
                const char            *method,
                GVariant              *parameters,
                GDBusMethodInvocation *invocation,
                gpointer               user_data)
{
  MetaAmdDisplayColor *service = user_data;
  DisplayColorMonitor *entry;
  const char *session_status;
  const char *id;
  double saturation = DEFAULT_SATURATION;

  if (!service->owns_name)
    {
      return_error (invocation, "Unavailable", "The display color service is inactive.");
      return;
    }

  if (g_str_equal (method, "ListMonitors"))
    {
      handle_list (service, invocation);
      return;
    }

  session_status = get_session_status (service);
  if (session_status)
    {
      return_error (invocation, "Unavailable", session_status);
      return;
    }

  if (g_str_equal (method, "Confirm") || g_str_equal (method, "Cancel"))
    {
      guint token;
      g_autoptr (GError) error = NULL;

      g_variant_get (parameters, "(u)", &token);
      entry = find_preview (service, token);
      if (!entry || g_strcmp0 (entry->owner, sender) != 0)
        {
          return_error (invocation, "InvalidPreview", "The preview is no longer available.");
          return;
        }

      if (g_get_monotonic_time () >= entry->deadline)
        {
          if (!cancel_preview (entry, &error))
            return_error (invocation, "RecoveryRequired", error->message);
          else
            return_error (invocation, "InvalidPreview", "The preview timed out.");
          emit_changed (service);
          return;
        }

      if (g_str_equal (method, "Confirm"))
        {
          handle_confirm (entry, invocation);
          return;
        }

      if (cancel_preview (entry, &error))
        g_dbus_method_invocation_return_value (invocation, NULL);
      else
        return_error (invocation, "RecoveryRequired", error->message);

      emit_changed (service);
      return;
    }

  if (g_str_equal (method, "Preview"))
    g_variant_get (parameters, "(&sd)", &id, &saturation);
  else if (g_str_equal (method, "Reset"))
    g_variant_get (parameters, "(&s)", &id);
  else
    {
      g_dbus_method_invocation_return_error (invocation, G_DBUS_ERROR,
                                             G_DBUS_ERROR_UNKNOWN_METHOD,
                                             "Unknown display color method.");
      return;
    }

  entry = find_monitor (service, id);
  if (!entry)
    return_error (invocation, "StaleMonitor", "The display layout changed. Select the display again.");
  else if (!entry->available)
    return_error (invocation, "Unavailable", entry->reason);
  else if (entry->token)
    return_error (invocation, "Busy", "A preview is already open for this display.");
  else if (!valid_saturation (saturation))
    return_error (invocation, "InvalidSaturation", "Saturation must be between 0 and 150 percent.");
  else if (g_str_equal (method, "Preview"))
    handle_preview (entry, sender, saturation, invocation);
  else
    handle_reset (entry, invocation);
}

static const GDBusInterfaceVTable color_vtable =
{
  .method_call = on_method_call,
};

static void
on_peer_owner_changed (GDBusConnection *connection,
                       const char      *sender_name,
                       const char      *object_path,
                       const char      *interface_name,
                       const char      *signal_name,
                       GVariant        *parameters,
                       gpointer         user_data)
{
  MetaAmdDisplayColor *service = user_data;
  const char *name;
  const char *old_owner;
  const char *new_owner;
  gboolean changed = FALSE;
  guint i;

  if (!service->owns_name)
    return;

  g_variant_get (parameters, "(&s&s&s)", &name, &old_owner, &new_owner);
  if (name[0] != ':' || !old_owner[0] || new_owner[0])
    return;

  for (i = 0; i < service->monitors->len; i++)
    {
      DisplayColorMonitor *entry = g_ptr_array_index (service->monitors, i);
      g_autoptr (GError) error = NULL;

      if (g_strcmp0 (entry->owner, name) != 0)
        continue;

      if (!cancel_preview (entry, &error))
        g_warning ("Could not roll back AMD display color preview: %s", error->message);
      changed = TRUE;
    }

  if (changed)
    emit_changed (service);
}

static void
unregister_service (MetaAmdDisplayColor *service)
{
  if (service->peer_watch_id)
    {
      g_dbus_connection_signal_unsubscribe (service->connection,
                                            service->peer_watch_id);
      service->peer_watch_id = 0;
    }

  if (service->object_id)
    {
      g_dbus_connection_unregister_object (service->connection, service->object_id);
      service->object_id = 0;
    }

  g_clear_object (&service->connection);
}

static void
on_bus_acquired (GDBusConnection *connection,
                 const char      *name,
                 gpointer         user_data)
{
  MetaAmdDisplayColor *service = user_data;
  g_autoptr (GError) error = NULL;

  if (!service->manager)
    return;

  unregister_service (service);
  service->connection = g_object_ref (connection);
  service->object_id =
    g_dbus_connection_register_object (connection, COLOR_PATH,
                                       service->introspection->interfaces[0],
                                       &color_vtable, g_atomic_rc_box_acquire (service),
                                       g_atomic_rc_box_release, &error);
  if (!service->object_id)
    {
      g_atomic_rc_box_release (service);
      g_warning ("Could not register AMD display color service: %s", error->message);
      return;
    }

  service->peer_watch_id =
    g_dbus_connection_signal_subscribe (connection,
                                        "org.freedesktop.DBus",
                                        "org.freedesktop.DBus",
                                        "NameOwnerChanged",
                                        "/org/freedesktop/DBus",
                                        NULL,
                                        G_DBUS_SIGNAL_FLAGS_NONE,
                                        on_peer_owner_changed,
                                        g_atomic_rc_box_acquire (service),
                                        g_atomic_rc_box_release);
}

static void
on_name_acquired (GDBusConnection *connection,
                  const char      *name,
                  gpointer         user_data)
{
  MetaAmdDisplayColor *service = user_data;

  if (!service->object_id)
    return;

  service->owns_name = TRUE;
  schedule_probe (service, 0);
}

static void
on_name_lost (GDBusConnection *connection,
              const char      *name,
              gpointer         user_data)
{
  MetaAmdDisplayColor *service = user_data;
  gboolean was_active = service->owns_name;

  service->owns_name = FALSE;
  if (was_active)
    {
      restore_baseline (service, FALSE);
      rebuild_monitors (service, FALSE);
    }

  unregister_service (service);
}

MetaAmdDisplayColor *
meta_amd_display_color_new (MetaMonitorManager *manager,
                            ClutterStage       *stage)
{
  g_autofree char *directory =
    g_build_filename (g_get_user_config_dir (), "amd-driver-ubuntu", NULL);
  g_autofree char *disabled = g_build_filename (directory, "disable-display-color", NULL);
  g_autoptr (GError) error = NULL;
  MetaAmdDisplayColor *service;

  if (g_file_test (disabled, G_FILE_TEST_EXISTS))
    return NULL;

  service = g_atomic_rc_box_new0 (MetaAmdDisplayColor);
  service->introspection = g_dbus_node_info_new_for_xml (color_introspection, &error);
  if (!service->introspection)
    {
      g_warning ("Could not load AMD display color D-Bus interface: %s", error->message);
      g_atomic_rc_box_release (service);
      return NULL;
    }

  service->manager = manager;
  service->stage = stage;
  service->monitors = g_ptr_array_new_with_free_func ((GDestroyNotify) display_color_monitor_free);
  service->preferences_path = g_build_filename (directory, "display-color.ini", NULL);
  service->session_active = TRUE;
  service->monitor_signal_id =
    g_signal_connect (manager, "monitors-changed",
                      G_CALLBACK (on_configuration_changed), service);
  service->power_signal_id =
    g_signal_connect (manager, "power-save-mode-changed",
                      G_CALLBACK (on_configuration_changed), service);
  service->presented_signal_id =
    g_signal_connect (stage, "presented", G_CALLBACK (on_stage_presented), service);
  rebuild_monitors (service, TRUE);

  service->bus_owner_id =
    g_bus_own_name (G_BUS_TYPE_SESSION, COLOR_INTERFACE,
                    G_BUS_NAME_OWNER_FLAGS_DO_NOT_QUEUE,
                    on_bus_acquired, on_name_acquired, on_name_lost,
                    g_atomic_rc_box_acquire (service), g_atomic_rc_box_release);
  return service;
}

void
meta_amd_display_color_free (MetaAmdDisplayColor *service)
{
  if (service->owns_name)
    restore_baseline (service, FALSE);
  service->owns_name = FALSE;

  g_clear_handle_id (&service->probe_source_id, g_source_remove);
  g_clear_signal_handler (&service->monitor_signal_id, service->manager);
  g_clear_signal_handler (&service->power_signal_id, service->manager);
  g_clear_signal_handler (&service->presented_signal_id, service->stage);
  g_clear_handle_id (&service->bus_owner_id, g_bus_unown_name);
  unregister_service (service);
  service->manager = NULL;
  g_ptr_array_unref (service->monitors);
  g_dbus_node_info_unref (service->introspection);
  g_free (service->preferences_path);
  g_atomic_rc_box_release (service);
}

void
meta_amd_display_color_set_session_active (MetaAmdDisplayColor *service,
                                           gboolean             active)
{
  if (!service || service->session_active == active)
    return;

  // คืนค่าขณะ KMS ยังอนุญาตให้เขียน หากสิทธิ์ถูกถอนแล้ว KMS จะจัดการ CTM ตอน resume
  if (!active && service->owns_name)
    restore_baseline (service, TRUE);
  service->session_active = active;
  rebuild_monitors (service, TRUE);
}

void
meta_amd_display_color_set_suspending (MetaAmdDisplayColor *service,
                                      gboolean             suspending)
{
  if (!service || service->suspending == suspending)
    return;

  if (suspending && service->owns_name)
    restore_baseline (service, FALSE);
  service->suspending = suspending;
  rebuild_monitors (service, TRUE);
  if (!suspending)
    clutter_actor_queue_redraw (CLUTTER_ACTOR (service->stage));
}
