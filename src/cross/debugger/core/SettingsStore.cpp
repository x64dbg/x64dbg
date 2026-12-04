#include "core/SettingsStore.h"

#include <Configuration.h>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSaveFile>
#include <QStandardPaths>
#include <charconv>
#include <cstring>
#include <string_view>
#include <utility>

namespace
{
    std::string_view trimSpaces(std::string_view text)
    {
        while(!text.empty() && (text.front() == ' ' || text.front() == '\t'))
            text.remove_prefix(1);
        while(!text.empty() && (text.back() == ' ' || text.back() == '\t'))
            text.remove_suffix(1);
        return text;
    }

    bool parseHexUint(std::string_view text, duint & out)
    {
        text = trimSpaces(text);
        if(text.size() >= 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X'))
            text.remove_prefix(2);
        if(text.empty())
            return false;
        duint parsed = 0;
        const char* end = text.data() + text.size();
        const auto [ptr, ec] = std::from_chars(text.data(), end, parsed, 16);
        if(ec != std::errc{} || ptr != end)
            return false;
        out = parsed;
        return true;
    }

    bool needsEscaping(const std::string_view value)
    {
        if(value.empty())
            return false;
        if(value.front() == ' ' || value.front() == '\t' || value.back() == ' ' || value.back() == '\t')
            return true;
        return value.find_first_of("\"\r\n\t\\") != std::string_view::npos;
    }

    std::string escapeValue(const std::string_view value)
    {
        if(!needsEscaping(value))
            return std::string(value);

        std::string escaped;
        escaped.reserve(value.size() + 2);
        escaped.push_back('"');
        for(const char ch : value)
        {
            switch(ch)
            {
            case '"':
                escaped += "\\\"";
                break;
            case '\\':
                escaped += "\\\\";
                break;
            case '\r':
                escaped += "\\r";
                break;
            case '\n':
                escaped += "\\n";
                break;
            case '\t':
                escaped += "\\t";
                break;
            default:
                escaped.push_back(ch);
                break;
            }
        }
        escaped.push_back('"');
        return escaped;
    }

    std::string unescapeValue(const std::string_view quoted)
    {
        std::string result;
        result.reserve(quoted.size());
        bool escaped = false;
        for(const char ch : quoted)
        {
            if(!escaped)
            {
                if(ch == '\\')
                    escaped = true;
                else
                    result.push_back(ch);
                continue;
            }
            switch(ch)
            {
            case 'r':
                result.push_back('\r');
                break;
            case 'n':
                result.push_back('\n');
                break;
            case 't':
                result.push_back('\t');
                break;
            default:
                result.push_back(ch);
                break;
            }
            escaped = false;
        }
        if(escaped)
            result.push_back('\\');
        return result;
    }

    bool validIdentifier(const std::string_view text)
    {
        return !text.empty() && text.find_first_of("[]=\r\n") == std::string_view::npos;
    }
}

SettingsStore::SettingsStore(QString filePath)
    : mFilePath(std::move(filePath))
{
    loadFromDisk();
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

void SettingsStore::loadFromDisk()
{
    QFile file(mFilePath);
    if(!file.open(QIODevice::ReadOnly))
        return;

    const QByteArray bytes = file.readAll();
    std::string_view data(bytes.constData(), static_cast<size_t>(bytes.size()));
    if(data.size() >= 3 &&
            static_cast<unsigned char>(data[0]) == 0xEF &&
            static_cast<unsigned char>(data[1]) == 0xBB &&
            static_cast<unsigned char>(data[2]) == 0xBF)
    {
        data.remove_prefix(3);
    }

    std::lock_guard lock(mMutex);
    mSections.clear();

    std::string currentSection;
    while(!data.empty())
    {
        const size_t nl = data.find('\n');
        std::string_view line = nl == std::string_view::npos ? data : data.substr(0, nl);
        data = nl == std::string_view::npos ? std::string_view{} :
               data.substr(nl + 1);
        if(!line.empty() && line.back() == '\r')
            line.remove_suffix(1);
        line = trimSpaces(line);
        if(line.empty() || line.front() == ';')
            continue;

        if(line.front() == '[' && line.back() == ']' && line.size() >= 2)
        {
            const std::string_view sec = trimSpaces(line.substr(1, line.size() - 2));
            currentSection = validIdentifier(sec) ? std::string(sec) : std::string{};
            continue;
        }

        if(currentSection.empty())
            continue;

        const size_t eq = line.find('=');
        if(eq == std::string_view::npos)
            continue;

        const std::string_view key = trimSpaces(line.substr(0, eq));
        if(!validIdentifier(key))
            continue;

        std::string_view rawValue = trimSpaces(line.substr(eq + 1));
        std::string value;
        if(rawValue.size() >= 2 && rawValue.front() == '"' && rawValue.back() == '"')
            value = unescapeValue(rawValue.substr(1, rawValue.size() - 2));
        else
            value = std::string(rawValue);

        if(!value.empty())
            mSections[currentSection][std::string(key)] = std::move(value);
    }
}

std::string SettingsStore::serializeLocked() const
{
    std::string output;
    for(const auto & [section, entries] : mSections)
    {
        if(entries.empty())
            continue;
        if(!output.empty())
            output += "\r\n";
        output += '[';
        output += section;
        output += "]\r\n";
        for(const auto & [key, value] : entries)
        {
            if(key.empty() || value.empty())
                continue;
            output += key;
            output += '=';
            output += escapeValue(value);
            output += "\r\n";
        }
    }
    return output;
}

bool SettingsStore::get(const char* section, const char* key, char* value, const size_t maxSize)
{
    if(!section || !key || !value || maxSize == 0)
        return false;

    const std::string_view sec = trimSpaces(section);
    const std::string_view k = trimSpaces(key);
    if(!validIdentifier(sec) || !validIdentifier(k))
        return false;

    std::lock_guard lock(mMutex);
    const auto secIt = mSections.find(std::string(sec));
    if(secIt == mSections.end())
        return false;
    const auto keyIt = secIt->second.find(std::string(k));
    if(keyIt == secIt->second.end() || keyIt->second.empty() || keyIt->second.size() >= maxSize)
        return false;

    std::memcpy(value, keyIt->second.data(), keyIt->second.size() + 1);
    return true;
}

bool SettingsStore::set(const char* section, const char* key, const char* value)
{
    if(!section)
        return false;

    const std::string_view sec = trimSpaces(section);
    if(!validIdentifier(sec))
        return false;

    if(!key)
    {
        std::lock_guard lock(mMutex);
        if(mSections.erase(std::string(sec)) > 0)
            mDirty = true;
        return true;
    }

    const std::string_view k = trimSpaces(key);
    if(!validIdentifier(k))
        return false;

    std::lock_guard lock(mMutex);
    const std::string secKey(sec);
    const std::string keyStr(k);

    if(!value || value[0] == '\0')
    {
        const auto secIt = mSections.find(secKey);
        if(secIt != mSections.end())
        {
            if(secIt->second.erase(keyStr) > 0)
                mDirty = true;
            if(secIt->second.empty())
                mSections.erase(secIt);
        }
        return true;
    }

    auto & entries = mSections[secKey];
    auto it = entries.find(keyStr);
    if(it != entries.end() && it->second == value)
        return true;

    entries[keyStr] = value;
    mDirty = true;
    return true;
}

bool SettingsStore::flush()
{
    std::lock_guard lock(mMutex);
    if(!mDirty)
        return true;

    const QString dir = QFileInfo(mFilePath).absolutePath();
    if(!dir.isEmpty() && !QDir().mkpath(dir))
        return false;

    const std::string payload = serializeLocked();
    QSaveFile file(mFilePath);
    if(!file.open(QIODevice::WriteOnly))
        return false;

    const qint64 written = file.write(payload.data(), static_cast<qint64>(payload.size()));
    if(written != static_cast<qint64>(payload.size()))
    {
        file.cancelWriting();
        return false;
    }
    if(!file.commit())
        return false;

    mDirty = false;
    return true;
}

void SettingsStore::loadIntoConfiguration() const
{
    Configuration* cfg = Config();
    if(!cfg)
        return;

    std::lock_guard lock(mMutex);
    for(const auto & [secName, entries] : mSections)
    {
        const QString qSec = QString::fromUtf8(secName.data(), static_cast<int>(secName.size()));
        const auto boolSecIt = cfg->Bools.find(qSec);
        const auto uintSecIt = cfg->Uints.find(qSec);
        if(boolSecIt == cfg->Bools.end() && uintSecIt == cfg->Uints.end())
            continue;

        for(const auto & [keyName, valStr] : entries)
        {
            duint parsed = 0;
            if(!parseHexUint(valStr, parsed))
                continue;
            const QString qKey = QString::fromUtf8(keyName.data(), static_cast<int>(keyName.size()));
            if(boolSecIt != cfg->Bools.end())
            {
                const auto boolIt = boolSecIt.value().find(qKey);
                if(boolIt != boolSecIt.value().end())
                    boolIt.value() = (parsed != 0);
            }
            if(uintSecIt != cfg->Uints.end())
            {
                const auto uintIt = uintSecIt.value().find(qKey);
                if(uintIt != uintSecIt.value().end())
                    uintIt.value() = parsed;
            }
        }
    }
}
