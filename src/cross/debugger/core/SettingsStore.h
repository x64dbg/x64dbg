#pragma once

#include <Bridge.h>
#include <QString>
#include <map>
#include <mutex>
#include <string>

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
    using KeyValueMap = std::map<std::string, std::string>;
    using SectionMap = std::map<std::string, KeyValueMap>;

    void loadFromDisk();
    [[nodiscard]] std::string serializeLocked() const;

    QString mFilePath;
    mutable std::mutex mMutex;
    SectionMap mSections;
    bool mDirty = false;
};
