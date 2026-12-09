#ifndef HARUKAZE_PLUGIN_H
#define HARUKAZE_PLUGIN_H

#ifdef __cplusplus
extern "C" {
#endif

/* C ABI exported by libharukaze.so (loaded from userdata by the Launcher patch).
 * The returned object is a QWidget* owned by parent; do not delete explicitly. */
void *harukaze_create_widget(void *parent_widget);

/* Operator routing callbacks: return non-zero when consumed by HaruKaze,
 * or 0 to let the host fallback / exit path execute. */
int harukaze_key_up(void *page);
int harukaze_key_down(void *page);
int harukaze_key_enter(void *page, void *qsp);
int harukaze_key_enter_long(void *page, int ms);
int harukaze_key_back(void *page);
int harukaze_key_back_long(void *page, int ms);
int harukaze_key_left(void *page);
int harukaze_key_right(void *page);

#ifdef __cplusplus
}
#endif

#endif
