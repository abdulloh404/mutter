#ifndef SCREENVEIL_BRIDGE_H
#define SCREENVEIL_BRIDGE_H

#include <gio/gio.h>

G_BEGIN_DECLS

typedef struct ScreenVeilBridge ScreenVeilBridge;

// คืน a(tuss) แบบ transfer-full ตามลำดับ stamp, stable sequence, App ID และชื่อหน้าต่าง
typedef GVariant *(*ScreenVeilListWindowsFunc)(gpointer user_data);
typedef void (*ScreenVeilFilterChangedFunc)(gpointer user_data);

/* สร้าง ใช้ และทำลาย bridge บน main context ของ compositor
 * ตรวจ is_ready ก่อนส่งเฟรมแชร์ เพราะนโยบายพร้อมหลังได้รับกฎชุดแรก
 */
ScreenVeilBridge *screenveil_bridge_new(ScreenVeilListWindowsFunc list_windows,
                                        ScreenVeilFilterChangedFunc filter_changed,
                                        gpointer user_data);
void screenveil_bridge_free(ScreenVeilBridge *bridge);
gboolean screenveil_bridge_is_ready(const ScreenVeilBridge *bridge);
gboolean screenveil_bridge_should_hide(const ScreenVeilBridge *bridge,
                                       guint64 id,
                                       const char *app_id,
                                       const char *title);
void screenveil_bridge_forget_window(ScreenVeilBridge *bridge,
                                     guint64 id);
void screenveil_bridge_stream_started(ScreenVeilBridge *bridge);
void screenveil_bridge_stream_stopped(ScreenVeilBridge *bridge);

G_END_DECLS

#endif
