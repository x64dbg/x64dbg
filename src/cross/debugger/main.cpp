#include <Bridge.h>
#include <CrossAccessible.h>
#include <QCoreApplication>
#include <QDarkApplication.h>
#include <QFileInfo>
#include <QIcon>
#include <QStandardPaths>
#include <QTimer>
#include <StringUtil.h>
#include <cstdio>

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

    QStringList cliArgs = QCoreApplication::arguments().mid(1);
    QString targetPath;
    QStringList targetArgs;
    if(!cliArgs.isEmpty())
    {
        if(cliArgs.first() == QLatin1String("-h") || cliArgs.first() == QLatin1String("--help"))
        {
            std::printf("Usage: %s [--help | --version] [--] [binary [args...]]\n",
                        argc > 0 && argv[0] ? argv[0] : "x64dbg");
            return 0;
        }
        if(cliArgs.first() == QLatin1String("-v") || cliArgs.first() == QLatin1String("--version"))
        {
            const QByteArray version = (ToDateString(GetCompileDate()) + ", " __TIME__).toUtf8();
            std::printf("x64dbg (%s)\n", version.constData());
            return 0;
        }
        if(cliArgs.first() == QLatin1String("--"))
            cliArgs.removeFirst();
        if(!cliArgs.isEmpty())
        {
            targetPath = cliArgs.takeFirst();
            if(QFileInfo::exists(targetPath))
                targetPath = QFileInfo(targetPath).absoluteFilePath();
            else if(!targetPath.contains('/'))
            {
                const QString found = QStandardPaths::findExecutable(targetPath);
                if(!found.isEmpty())
                    targetPath = found;
            }
            targetArgs = std::move(cliArgs);
        }
    }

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
        if(!targetPath.isEmpty())
        {
            QTimer::singleShot(0, &w, [&w, targetPath, targetArgs]
            {
                w.openTarget(targetPath, targetArgs);
            });
        }
        result = app.exec();
    }
    BridgeSettingFlush();
    BridgeSetSettingsProvider(nullptr);
    return result;
}
