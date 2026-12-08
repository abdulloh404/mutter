#ifndef SCREENVEIL_RULES_HPP
#define SCREENVEIL_RULES_HPP

#include <glib.h>

#include <cstring>
#include <string>
#include <unordered_set>
#include <vector>

namespace screenveil
{

  class Rules
  {
  public:
    bool replace(GVariant *rules)
    {
      if (!g_variant_is_of_type(rules, G_VARIANT_TYPE("a(ss)")))
        return false;

      std::vector<Rule> replacement;
      GVariantIter iter;
      const char *app_id;
      const char *title;
      g_variant_iter_init(&iter, rules);
      while (g_variant_iter_loop(&iter, "(&s&s)", &app_id, &title))
      {
        if (is_blank(app_id) || (*title && is_blank(title)))
          return false;

        replacement.push_back({app_id, title});
      }

      // ตรวจทุกกฎให้ครบก่อนแทนที่ เพื่อเก็บชุดเดิมเมื่อข้อมูลใหม่ใช้ไม่ได้
      rules_.swap(replacement);
      ready_ = true;
      return true;
    }

    bool is_ready() const
    {
      return ready_;
    }

    void reset()
    {
      ready_ = false;
      rules_.clear();
      temporary_.clear();
    }

    bool set_temporary(guint64 id, bool hidden)
    {
      if (hidden)
        return temporary_.insert(id).second;
      return temporary_.erase(id) != 0;
    }

    bool is_temporarily_hidden(guint64 id) const
    {
      return temporary_.count(id) != 0;
    }

    bool should_hide(guint64 id,
                     const char *app_id,
                     const char *title) const
    {
      if (!ready_ || is_temporarily_hidden(id))
        return true;

      app_id = app_id ? app_id : "";
      title = title ? title : "";
      for (const Rule &rule : rules_)
      {
        if (rule.app_id == app_id && std::strstr(title, rule.title.c_str()))
          return true;
      }

      return false;
    }

  private:
    struct Rule
    {
      std::string app_id;
      std::string title;
    };

    static bool is_blank(const char *value)
    {
      for (const char *character = value; *character; character = g_utf8_next_char(character))
      {
        if (!g_unichar_isspace(g_utf8_get_char(character)))
          return false;
      }
      return true;
    }

    bool ready_ = false;
    std::vector<Rule> rules_;
    std::unordered_set<guint64> temporary_;
  };

}

#endif
