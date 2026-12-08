#ifndef HARUKAZE_PLUGIN_H
#define HARUKAZE_PLUGIN_H

#ifdef __cplusplus
extern "C" {
#endif

/* C ABI exported by libharukaze.so (loaded from userdata by F21 Launcher patch).
 * The returned object is a QWidget* owned by parent; do not delete explicitly. */
void *harukaze_create_widget(void *parent_widget);

#ifdef __cplusplus
}
#endif

#endif
