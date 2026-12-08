#include "screenveil-bridge.h"
#include "screenveil-rules.hpp"

#include <cstring>
#include <memory>

struct ScreenVeilBridge
{
  gatomicrefcount refs;
  ScreenVeilListWindowsFunc list_windows;
  ScreenVeilFilterChangedFunc filter_changed;
  gpointer user_data;
  GDBusNodeInfo *node;
  GDBusConnection *connection = nullptr;
  guint registration_id = 0;
  guint owner_id = 0;
  guint64 streams = 0;
  bool name_owned = false;
  bool closing = false;
  screenveil::Rules rules;
};

namespace
{

  constexpr char name[] = "io.github.abdulloh404.ScreenVeil.Compositor";
  constexpr char path[] = "/io/github/abdulloh404/ScreenVeil/Compositor";
  constexpr guint32 protocol_version = 2;
  constexpr guint32 shell_capture_version = 3;
  constexpr char introspection[] =
      "<node>"
      "  <interface name='io.github.abdulloh404.ScreenVeil.Compositor'>"
      "    <method name='GetStatus'>"
      "      <arg type='u' direction='out'/>"
      "      <arg type='s' direction='out'/>"
      "    </method>"
      "    <method name='GetShellCaptureVersion'>"
      "      <arg type='u' direction='out'/>"
      "    </method>"
      "    <method name='ListWindows'>"
      "      <arg type='a(tssb)' direction='out'/>"
      "    </method>"
      "    <method name='ListHiddenShellWindows'>"
      "      <arg type='au' direction='out'/>"
      "    </method>"
      "    <signal name='HiddenShellWindowsChanged'/>"
      "    <method name='ListTemporarilyHiddenWindows'>"
      "      <arg type='au' direction='out'/>"
      "    </method>"
      "    <signal name='TemporaryHiddenWindowsChanged'/>"
      "    <method name='SetWindowHidden'>"
      "      <arg type='t' direction='in'/>"
      "      <arg type='b' direction='in'/>"
      "    </method>"
      "    <method name='SetHiddenRules'>"
      "      <arg type='a(ss)' direction='in'/>"
      "    </method>"
      "  </interface>"
      "</node>";

  using VariantPtr = std::unique_ptr<GVariant, decltype(&g_variant_unref)>;

  ScreenVeilBridge *
  bridge_ref(ScreenVeilBridge *bridge)
  {
    g_atomic_ref_count_inc(&bridge->refs);
    return bridge;
  }

  void
  bridge_unref(gpointer data)
  {
    auto *bridge = static_cast<ScreenVeilBridge *>(data);
    if (g_atomic_ref_count_dec(&bridge->refs))
    {
      if (bridge->node)
        g_dbus_node_info_unref(bridge->node);
      delete bridge;
    }
  }

  void
  emit_windows_changed(ScreenVeilBridge *bridge, const char *signal) noexcept
  {
    if (bridge->name_owned && bridge->connection)
      g_dbus_connection_emit_signal(bridge->connection, nullptr, path, name,
                                    signal, nullptr, nullptr);
  }

  void
  notify_filter_changed(ScreenVeilBridge *bridge) noexcept
  {
    // อนุญาตให้ callback ขอวาดเฟรมใหม่ได้โดยไม่มี exception หลุดผ่าน C ABI
    try
    {
      if (bridge->filter_changed)
        bridge->filter_changed(bridge->user_data);
    }
    catch (...)
    {
      g_warning("ScreenVeil filter-changed callback failed");
    }
    emit_windows_changed(bridge, "HiddenShellWindowsChanged");
  }

  VariantPtr
  get_windows(ScreenVeilBridge *bridge)
  {
    GVariant *value = bridge->list_windows(bridge->user_data);
    VariantPtr windows(value ? g_variant_take_ref(value) : nullptr,
                       g_variant_unref);
    if (windows && !g_variant_is_of_type(windows.get(), G_VARIANT_TYPE("a(tuss)")))
      windows.reset();
    return windows;
  }

  bool
  has_window(GVariant *windows, guint64 wanted_id)
  {
    GVariantIter iter;
    guint64 id;
    guint32 stable_sequence;
    const char *app_id;
    const char *title;
    g_variant_iter_init(&iter, windows);
    while (g_variant_iter_loop(&iter, "(tu&s&s)", &id, &stable_sequence, &app_id, &title))
    {
      if (id == wanted_id)
        return true;
    }
    return false;
  }

  void
  reply_windows(ScreenVeilBridge *bridge,
                GVariant *windows,
                GDBusMethodInvocation *invocation)
  {
    GVariantBuilder builder;
    g_variant_builder_init(&builder, G_VARIANT_TYPE("a(tssb)"));
    GVariantIter iter;
    guint64 id;
    guint32 stable_sequence;
    const char *app_id;
    const char *title;
    g_variant_iter_init(&iter, windows);
    while (g_variant_iter_loop(&iter, "(tu&s&s)", &id, &stable_sequence, &app_id, &title))
    {
      gboolean hidden = screenveil_bridge_should_hide(bridge, id, app_id, title);
      g_variant_builder_add(&builder, "(tssb)", id, app_id, title, hidden);
    }
    g_dbus_method_invocation_return_value(
        invocation, g_variant_new("(@a(tssb))", g_variant_builder_end(&builder)));
  }

  void
  reply_hidden_shell_windows(ScreenVeilBridge *bridge,
                             GVariant *windows,
                             bool temporary_only,
                             GDBusMethodInvocation *invocation)
  {
    GVariantBuilder builder;
    g_variant_builder_init(&builder, G_VARIANT_TYPE("au"));
    if (windows)
    {
      GVariantIter iter;
      guint64 id;
      guint32 stable_sequence;
      const char *app_id;
      const char *title;
      g_variant_iter_init(&iter, windows);
      while (g_variant_iter_loop(&iter, "(tu&s&s)", &id, &stable_sequence, &app_id, &title))
      {
        bool hidden = temporary_only ? bridge->rules.is_temporarily_hidden(id)
                                     : bridge->rules.should_hide(id, app_id, title);
        if (hidden)
          g_variant_builder_add(&builder, "u", stable_sequence);
      }
    }
    g_dbus_method_invocation_return_value(
        invocation, g_variant_new("(@au)", g_variant_builder_end(&builder)));
  }

  bool
  dispatch(ScreenVeilBridge *bridge,
           const char *method,
           GVariant *parameters,
           GDBusMethodInvocation *invocation)
  {
    if (bridge->closing || !bridge->name_owned)
    {
      g_dbus_method_invocation_return_error_literal(
          invocation, G_DBUS_ERROR, G_DBUS_ERROR_FAILED,
          "The ScreenVeil compositor bridge is unavailable.");
      return false;
    }

    if (std::strcmp(method, "GetStatus") == 0)
    {
      bool active = screenveil_bridge_is_ready(bridge) && bridge->streams > 0;
      g_dbus_method_invocation_return_value(
          invocation, g_variant_new("(us)", protocol_version, active ? "active" : "idle"));
      return false;
    }

    if (std::strcmp(method, "GetShellCaptureVersion") == 0)
    {
      g_dbus_method_invocation_return_value(
          invocation, g_variant_new("(u)", shell_capture_version));
      return false;
    }

    if (std::strcmp(method, "SetHiddenRules") == 0)
    {
      VariantPtr rules(g_variant_get_child_value(parameters, 0), g_variant_unref);
      if (!bridge->rules.replace(rules.get()))
      {
        g_dbus_method_invocation_return_error_literal(
            invocation, G_DBUS_ERROR, G_DBUS_ERROR_INVALID_ARGS,
            "Each hidden-window rule needs an app ID and a valid title filter.");
        return false;
      }
      g_dbus_method_invocation_return_value(invocation, nullptr);
      return true;
    }

    bool list = std::strcmp(method, "ListWindows") == 0;
    bool list_temporary = std::strcmp(method, "ListTemporarilyHiddenWindows") == 0;
    bool list_hidden_shell = list_temporary || std::strcmp(method, "ListHiddenShellWindows") == 0;
    bool set_hidden = std::strcmp(method, "SetWindowHidden") == 0;
    if (!list && !list_hidden_shell && !set_hidden)
    {
      g_dbus_method_invocation_return_error_literal(
          invocation, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_METHOD,
          "Unknown ScreenVeil compositor method.");
      return false;
    }

    if (list_hidden_shell && !list_temporary && !screenveil_bridge_is_ready(bridge))
    {
      reply_hidden_shell_windows(bridge, nullptr, false, invocation);
      return false;
    }

    auto windows = get_windows(bridge);
    if (!windows)
    {
      g_dbus_method_invocation_return_error_literal(
          invocation, G_DBUS_ERROR, G_DBUS_ERROR_FAILED,
          "Could not enumerate the compositor windows.");
      return false;
    }
    if (list)
    {
      reply_windows(bridge, windows.get(), invocation);
      return false;
    }
    if (list_hidden_shell)
    {
      reply_hidden_shell_windows(bridge, windows.get(), list_temporary, invocation);
      return false;
    }

    guint64 id;
    gboolean hidden;
    g_variant_get(parameters, "(tb)", &id, &hidden);
    if (!has_window(windows.get(), id))
    {
      g_dbus_method_invocation_return_error_literal(
          invocation, G_DBUS_ERROR, G_DBUS_ERROR_INVALID_ARGS,
          "This window is no longer available. Refresh the window list.");
      return false;
    }

    bool changed = bridge->rules.set_temporary(id, hidden);
    g_dbus_method_invocation_return_value(invocation, nullptr);
    if (changed)
      emit_windows_changed(bridge, "TemporaryHiddenWindowsChanged");
    return changed;
  }

  void
  method_call(GDBusConnection *,
              const char *,
              const char *,
              const char *,
              const char *method,
              GVariant *parameters,
              GDBusMethodInvocation *invocation,
              gpointer data) noexcept
  {
    auto *bridge = static_cast<ScreenVeilBridge *>(data);
    bool changed;
    try
    {
      changed = dispatch(bridge, method, parameters, invocation);
    }
    catch (...)
    {
      g_dbus_method_invocation_return_error_literal(
          invocation, G_DBUS_ERROR, G_DBUS_ERROR_FAILED,
          "Could not process the ScreenVeil compositor request.");
      return;
    }
    if (changed)
      notify_filter_changed(bridge);
  }

  const GDBusInterfaceVTable vtable = {method_call, nullptr, nullptr, {}};

  void
  unregister_object(ScreenVeilBridge *bridge)
  {
    if (bridge->registration_id)
    {
      g_dbus_connection_unregister_object(bridge->connection,
                                          bridge->registration_id);
      bridge->registration_id = 0;
    }
    g_clear_object(&bridge->connection);
  }

  void
  bus_acquired(GDBusConnection *connection,
               const char *,
               gpointer data)
  {
    auto *bridge = static_cast<ScreenVeilBridge *>(data);
    if (bridge->closing)
      return;

    GError *error = nullptr;
    auto *interface = g_dbus_node_info_lookup_interface(bridge->node, name);
    bridge->registration_id =
        g_dbus_connection_register_object(connection, path, interface, &vtable,
                                          bridge_ref(bridge), bridge_unref, &error);
    if (!bridge->registration_id)
    {
      bridge_unref(bridge);
      g_warning("Could not register the ScreenVeil compositor bridge: %s", error->message);
      g_error_free(error);
      return;
    }

    bridge->connection = G_DBUS_CONNECTION(g_object_ref(connection));
  }

  void
  name_acquired(GDBusConnection *,
                const char *,
                gpointer data)
  {
    auto *bridge = static_cast<ScreenVeilBridge *>(data);
    if (!bridge->closing)
      bridge->name_owned = bridge->registration_id != 0;
  }

  void
  name_lost(GDBusConnection *connection,
            const char *,
            gpointer data)
  {
    auto *bridge = static_cast<ScreenVeilBridge *>(data);
    if (bridge->closing)
      return;

    bool was_ready = screenveil_bridge_is_ready(bridge);
    bridge->name_owned = false;
    bridge->rules.reset();
    if (!connection)
      unregister_object(bridge);
    if (was_ready)
      notify_filter_changed(bridge);
  }

}

ScreenVeilBridge *
screenveil_bridge_new(ScreenVeilListWindowsFunc list_windows,
                      ScreenVeilFilterChangedFunc filter_changed,
                      gpointer user_data)
{
  g_return_val_if_fail(list_windows != nullptr, nullptr);

  ScreenVeilBridge *bridge;
  try
  {
    bridge = new ScreenVeilBridge;
  }
  catch (...)
  {
    return nullptr;
  }
  g_atomic_ref_count_init(&bridge->refs);
  bridge->list_windows = list_windows;
  bridge->filter_changed = filter_changed;
  bridge->user_data = user_data;
  GError *error = nullptr;
  bridge->node = g_dbus_node_info_new_for_xml(introspection, &error);
  if (!bridge->node)
  {
    g_warning("Could not parse the ScreenVeil compositor interface: %s", error->message);
    g_error_free(error);
    bridge_unref(bridge);
    return nullptr;
  }
  bridge->owner_id =
      g_bus_own_name(G_BUS_TYPE_SESSION, name, G_BUS_NAME_OWNER_FLAGS_DO_NOT_QUEUE,
                     bus_acquired, name_acquired, name_lost,
                     bridge_ref(bridge), bridge_unref);
  return bridge;
}

void screenveil_bridge_free(ScreenVeilBridge *bridge)
{
  if (!bridge)
    return;

  // GIO อาจยังถือ callback ที่รอ main context อยู่ จึงให้ destroy notify คืน reference
  bridge->closing = true;
  g_bus_unown_name(bridge->owner_id);
  unregister_object(bridge);
  bridge_unref(bridge);
}

gboolean
screenveil_bridge_is_ready(const ScreenVeilBridge *bridge)
{
  return bridge && !bridge->closing && bridge->name_owned && bridge->rules.is_ready();
}

gboolean
screenveil_bridge_should_hide(const ScreenVeilBridge *bridge,
                              guint64 id,
                              const char *app_id,
                              const char *title)
{
  if (!screenveil_bridge_is_ready(bridge))
    return TRUE;

  try
  {
    return bridge->rules.should_hide(id, app_id, title);
  }
  catch (...)
  {
    return TRUE;
  }
}

void screenveil_bridge_forget_window(ScreenVeilBridge *bridge,
                                     guint64 id)
{
  try
  {
    if (bridge && bridge->rules.set_temporary(id, false))
    {
      emit_windows_changed(bridge, "TemporaryHiddenWindowsChanged");
      notify_filter_changed(bridge);
    }
  }
  catch (...)
  {
    g_warning("Could not remove the ScreenVeil rule for a closed window");
  }
}

void screenveil_bridge_stream_started(ScreenVeilBridge *bridge)
{
  if (bridge)
    ++bridge->streams;
}

void screenveil_bridge_stream_stopped(ScreenVeilBridge *bridge)
{
  if (bridge && bridge->streams > 0)
    --bridge->streams;
}
