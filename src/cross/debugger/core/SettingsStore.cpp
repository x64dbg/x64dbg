#include "core/SettingsStore.h"

#include <Configuration.h>
#include <QDir>
#include <QFileInfo>
#include <QStandardPaths>
#include <QVariant>
#include <cstring>

SettingsStore::SettingsStore(const QString & filePath)
    : mFilePath(filePath),
      mSettings(filePath, QSettings::IniFormat)
{
#if QT_VERSION < QT_VERSION_CHECK(6, 0, 0)
    mSettings.setIniCodec("UTF-8");
#endif
}

SettingsStore::~SettingsStore()
{
    flush();
}

QString SettingsStore::defaultFilePath()
{
    QString dir = QStandardPaths::writableLocation(QStandardPaths::AppConfigLocation);
    if(dir.isEmpty())
        dir = QDir::homePath() + QStringLiteral("/.config/x64dbg");
    return QDir(dir).filePath(QStringLiteral("x64dbg.ini"));
}

bool SettingsStore::get(const char* section, const char* key, char* value, const size_t maxSize)
{
    if(!section || !key || !value || maxSize == 0)
        return false;

    std::lock_guard lock(mMutex);
    const QString group = QString::fromUtf8(section);
    const QString name = QString::fromUtf8(key);
    mSettings.beginGroup(group);
    const bool present = mSettings.contains(name);
    const QVariant var = present ? mSettings.value(name) : QVariant{};
    mSettings.endGroup();

    if(!present)
        return false;

#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
    const bool isList = var.typeId() == QMetaType::QStringList;
#else
    const bool isList = var.type() == QVariant::StringList;
#endif
    const QString text = isList ? var.toStringList().join(QLatin1Char(',')) : var.toString();
    const QByteArray utf8 = text.toUtf8();
    if(utf8.isEmpty() || static_cast<size_t>(utf8.size()) >= maxSize)
        return false;

    std::memcpy(value, utf8.constData(), static_cast<size_t>(utf8.size()) + 1);
    return true;
}

bool SettingsStore::set(const char* section, const char* key, const char* value)
{
    if(!section)
        return false;

    std::lock_guard lock(mMutex);
    const QString group = QString::fromUtf8(section);
    if(!key)
    {
        mSettings.remove(group);
        mDirty = true;
        return true;
    }

    const QString name = QString::fromUtf8(key);
    mSettings.beginGroup(group);
    if(!value || value[0] == '\0')
        mSettings.remove(name);
    else
        mSettings.setValue(name, QString::fromUtf8(value));
    mSettings.endGroup();
    mDirty = true;
    return true;
}

bool SettingsStore::flush()
{
    std::lock_guard lock(mMutex);
    if(!mDirty)
        return true;
    const QString dir = QFileInfo(mFilePath).absolutePath();
    if(!dir.isEmpty())
        QDir().mkpath(dir);
    mSettings.sync();
    const bool ok = mSettings.status() == QSettings::NoError;
    if(ok)
        mDirty = false;
    return ok;
}

void SettingsStore::loadIntoConfiguration() const
{
    Configuration* cfg = Config();
    if(!cfg)
        return;

    for(auto catIt = cfg->Bools.begin(); catIt != cfg->Bools.end(); ++catIt)
    {
        const QByteArray category = catIt.key().toUtf8();
        for(auto keyIt = catIt.value().begin(); keyIt != catIt.value().end(); ++keyIt)
        {
            duint setting = 0;
            if(BridgeSettingGetUint(category.constData(), keyIt.key().toUtf8().constData(), &setting))
                keyIt.value() = (setting != 0);
        }
    }

    for(auto catIt = cfg->Uints.begin(); catIt != cfg->Uints.end(); ++catIt)
    {
        const QByteArray category = catIt.key().toUtf8();
        for(auto keyIt = catIt.value().begin(); keyIt != catIt.value().end(); ++keyIt)
        {
            duint setting = 0;
            if(BridgeSettingGetUint(category.constData(), keyIt.key().toUtf8().constData(), &setting))
                keyIt.value() = setting;
        }
    }
}
