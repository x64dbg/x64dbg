#pragma once

#include <Bridge.h>
#include <QSettings>
#include <QString>
#include <mutex>

class SettingsStore final : public SettingsProvider
{
public:
    explicit SettingsStore(const QString & filePath = defaultFilePath());
    ~SettingsStore() override;

    [[nodiscard]] static QString defaultFilePath();
    [[nodiscard]] const QString & filePath() const { return mFilePath; }

    bool get(const char* section, const char* key, char* value, size_t maxSize) override;
    bool set(const char* section, const char* key, const char* value) override;
    bool flush() override;

    // Applies keys already present in the INI to Configuration bools and uints without touching theme colors or fonts.
    void loadIntoConfiguration() const;

private:
    QString mFilePath;
    mutable std::mutex mMutex;
    QSettings mSettings;
    bool mDirty = false;
};
