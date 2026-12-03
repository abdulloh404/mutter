#include "screenveil-bridge.h"
#include "screenveil-rules.hpp"

#include <initializer_list>
#include <utility>

namespace
{

  GVariant *
  no_windows(gpointer)
  {
    return g_variant_new_array(G_VARIANT_TYPE("(tuss)"), nullptr, 0);
  }

  void
  bridge_starts_unready()
  {
    auto *bridge = screenveil_bridge_new(no_windows, nullptr, nullptr);
    g_assert_nonnull(bridge);
    screenveil_bridge_stream_started(bridge);
    g_assert_false(screenveil_bridge_is_ready(bridge));
    g_assert_true(screenveil_bridge_should_hide(bridge, 1, "org.gnome.Terminal", "Private"));
    screenveil_bridge_forget_window(bridge, 1);
    screenveil_bridge_stream_stopped(bridge);
    screenveil_bridge_free(bridge);
  }

  bool
  replace(screenveil::Rules &rules,
          std::initializer_list<std::pair<const char *, const char *>> values)
  {
    GVariantBuilder builder;
    g_variant_builder_init(&builder, G_VARIANT_TYPE("a(ss)"));
    for (const auto &value : values)
      g_variant_builder_add(&builder, "(ss)", value.first, value.second);
    GVariant *variant = g_variant_ref_sink(g_variant_builder_end(&builder));
    bool replaced = rules.replace(variant);
    g_variant_unref(variant);
    return replaced;
  }

  void
  opens_after_first_valid_rule_set()
  {
    screenveil::Rules rules;
    g_assert_false(rules.is_ready());
    g_assert_true(rules.should_hide(42, "org.gnome.Terminal", "Terminal"));
    g_assert_true(replace(rules, {}));
    g_assert_true(rules.is_ready());
    g_assert_false(rules.should_hide(42, nullptr, nullptr));
    rules.reset();
    g_assert_false(rules.is_ready());
    g_assert_true(rules.should_hide(42, nullptr, nullptr));
  }

  void
  matches_literal_rules_and_temporary_hides()
  {
    screenveil::Rules rules;
    g_assert_true(replace(rules, {
                                     {"org.gnome.Terminal", "Private [1]"},
                                     {"org.gnome.Terminal", "Other"},
                                     {"org.gnome.Calculator", ""},
                                 }));
    g_assert_true(rules.should_hide(1, "org.gnome.Terminal", "Project Private [1]"));
    g_assert_true(rules.should_hide(2, "org.gnome.Terminal", "Other notes"));
    g_assert_false(rules.should_hide(3, "org.gnome.Terminal", "private [1]"));
    g_assert_false(rules.should_hide(4, "org.gnome.Terminal.Preview", "Private [1]"));
    g_assert_true(rules.should_hide(5, "org.gnome.Calculator", nullptr));
    g_assert_true(rules.set_temporary(3, true));
    g_assert_false(rules.set_temporary(3, true));
    g_assert_true(rules.should_hide(3, "org.gnome.Terminal", "private [1]"));
    g_assert_true(rules.set_temporary(3, false));
    g_assert_false(rules.should_hide(3, "org.gnome.Terminal", "private [1]"));
    g_assert_true(rules.set_temporary(1, true));
    g_assert_true(rules.set_temporary(1, false));
    g_assert_true(rules.should_hide(1, "org.gnome.Terminal", "Project Private [1]"));
  }

  void
  replaces_rules_atomically()
  {
    screenveil::Rules rules;
    g_assert_true(replace(rules, {{"org.gnome.Terminal", "Private"}}));
    g_assert_true(rules.set_temporary(2, true));
    g_assert_false(replace(rules, {
                                      {"org.gnome.Calculator", ""},
                                      {" ", "Private"},
                                  }));
    g_assert_false(replace(rules, {{"org.gnome.Terminal", "\t "}}));
    g_assert_true(rules.is_ready());
    g_assert_true(rules.should_hide(1, "org.gnome.Terminal", "Private"));
    g_assert_false(rules.should_hide(3, "org.gnome.Calculator", ""));
    g_assert_true(replace(rules, {{"org.gnome.Calculator", ""}}));
    g_assert_false(rules.should_hide(1, "org.gnome.Terminal", "Private"));
    g_assert_true(rules.should_hide(2, "org.gnome.Terminal", "Public"));
    g_assert_true(rules.should_hide(3, "org.gnome.Calculator", ""));
    rules.reset();
    g_assert_true(replace(rules, {}));
    g_assert_false(rules.should_hide(2, "org.gnome.Terminal", "Public"));
  }

}

int main(int argc, char **argv)
{
  g_test_init(&argc, &argv, nullptr);
  g_test_add_func("/screenveil/bridge/unready", bridge_starts_unready);
  g_test_add_func("/screenveil/rules/ready", opens_after_first_valid_rule_set);
  g_test_add_func("/screenveil/rules/match-and-temporary", matches_literal_rules_and_temporary_hides);
  g_test_add_func("/screenveil/rules/atomic-replace", replaces_rules_atomically);
  return g_test_run();
}
