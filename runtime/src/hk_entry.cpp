// hk-entry — standalone Qt view launched by F21 when the HaruKaze tab opens.
// Reuses the loaded Launcher process environment (Qt 5.3.2 + DirectFB).
#include <QtCore/qcoreapplication.h>
#include <QtWidgets/qapplication.h>
#include <QtWidgets/qwidget.h>
#include "harukaze_plugin.h"

int main(int argc, char **argv)
{
    QApplication app(argc, argv);
    QWidget *w = static_cast<QWidget *>(harukaze_create_widget(0));
    if (!w) return 2;
    w->showFullScreen();
    w->raise();
    return app.exec();
}
