#include <Bridge.h>
#include <CrossAccessible.h>
#include <QCoreApplication>
#include <QDarkApplication.h>
#include <QIcon>

#include "core/SettingsStore.h"
#include "gui/MainWindow.h"

int main(int argc, char* argv[])
{
    qRegisterMetaType<REGDUMP>("REGDUMP");
    qRegisterMetaType<QVector<DbgThreadInfo>>("QVector<DbgThreadInfo>");
    qRegisterMetaType<QVector<DbgMemoryPage>>("QVector<DbgMemoryPage>");
    qRegisterMetaType<QVector<DbgBreakpointInfo>>("QVector<DbgBreakpointInfo>");

#ifndef QT_NO_ACCESSIBILITY
    QAccessible::installFactory(crossAccessibleInterfaceFactory);
#endif

    QCoreApplication::setApplicationName(QStringLiteral("x64dbg"));
    QDarkApplication app(argc, argv);
    QIcon::setThemeSearchPaths({":/"});
    QIcon::setThemeName("Default");

    // Keep the debugger's dense data views while using the shared dark theme.
    QFont tableFont = Config()->Fonts["AbstractTableView"];
    tableFont.setPointSize(9);
    for(const auto* fontName : {"AbstractTableView", "Disassembly", "HexDump", "Stack", "Registers", "Log"})
        Config()->Fonts[fontName] = tableFont;

    SettingsStore settings;
    settings.loadIntoConfiguration();

    int result = 0;
    {
        MainWindow w(settings.filePath());
        BridgeSetSettingsProvider(&settings);
        Config()->loadWindowGeometry(&w);
        w.show();
        QDarkApplication::applyDarkTitleBar(&w);
        result = app.exec();
    }
    BridgeSettingFlush();
    BridgeSetSettingsProvider(nullptr);
    return result;
}
