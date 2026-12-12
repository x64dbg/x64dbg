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
#include <cstring>

#include "core/SettingsStore.h"
#include "gui/MainWindow.h"

int main(int argc, char* argv[])
{
    if(argc > 1 && argv[1])
    {
        if(std::strcmp(argv[1], "-h") == 0 || std::strcmp(argv[1], "--help") == 0)
        {
            std::printf("Usage: %s [--help | --version] [--] [binary [args...]]\n",
                        argv[0] ? argv[0] : "x64dbg");
            return 0;
        }
        if(std::strcmp(argv[1], "-v") == 0 || std::strcmp(argv[1], "--version") == 0)
        {
            const QByteArray version = (ToDateString(GetCompileDate()) + ", " __TIME__).toUtf8();
            std::printf("x64dbg (%s)\n", version.constData());
            return 0;
        }
    }

    qRegisterMetaType<REGDUMP>("REGDUMP");
    qRegisterMetaType<QVector<DbgThreadInfo>>("QVector<DbgThreadInfo>");
    qRegisterMetaType<QVector<DbgMemoryPage>>("QVector<DbgMemoryPage>");
    qRegisterMetaType<QVector<DbgBreakpointInfo>>("QVector<DbgBreakpointInfo>");

#ifndef QT_NO_ACCESSIBILITY
    QAccessible::installFactory(crossAccessibleInterfaceFactory);
#endif

    char fallbackArg0[] = "x64dbg";
    int qtArgc = 1;
    char* qtArgv[] = {(argc > 0 && argv[0]) ? argv[0] : fallbackArg0, nullptr};

    QCoreApplication::setApplicationName(QStringLiteral("x64dbg"));
    QDarkApplication app(qtArgc, qtArgv);

    QStringList cliArgs;
    cliArgs.reserve(argc > 1 ? argc - 1 : 0);
    for(int i = 1; i < argc; ++i)
    {
        if(argv[i])
            cliArgs.append(QString::fromLocal8Bit(argv[i]));
    }
    QString targetPath;
    QStringList targetArgs;
    if(!cliArgs.isEmpty())
    {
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

    // Preserve host icon theme search paths and fallback theme so Wayland CSD plugins
    // (such as QAdwaitaDecorations) can still resolve system window-*-symbolic.svg icons.
    const QString hostIconTheme = QIcon::themeName();
    QStringList iconSearchPaths = QIcon::themeSearchPaths();
    iconSearchPaths.prepend(QStringLiteral(":/"));
    if(!iconSearchPaths.contains(QStringLiteral("/usr/share/icons")))
        iconSearchPaths.append(QStringLiteral("/usr/share/icons"));
    QIcon::setThemeSearchPaths(iconSearchPaths);
    if(!hostIconTheme.isEmpty() && hostIconTheme != QLatin1String("Default"))
        QIcon::setFallbackThemeName(hostIconTheme);
    QIcon::setThemeName(QStringLiteral("Default"));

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
        result = QDarkApplication::exec();
    }
    BridgeSettingFlush();
    BridgeSetSettingsProvider(nullptr);
    return result;
}
