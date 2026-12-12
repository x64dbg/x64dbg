#pragma once

#include <ElfBug/api/elfbug_api.h>
#include <QString>
#include <array>
#include <string_view>

constexpr int kMaxLinuxSignal = 64;
using SignalFilterTable = std::array<ElfBugSignalFilter, kMaxLinuxSignal + 1>;

[[nodiscard]] bool signalFiltersEqual(const ElfBugSignalFilter & a, const ElfBugSignalFilter & b);
[[nodiscard]] QString linuxSignalName(int signal);
[[nodiscard]] QString linuxSignalDescription(int signal);
[[nodiscard]] bool isSynchronousFaultSignal(int signal);
[[nodiscard]] ElfBugSignalFilter defaultSignalFilter(int signal);
[[nodiscard]] SignalFilterTable defaultSignalFilterTable();

// Parses x64dbg's [Signals] Filters INI format: "0000000A-0000000A:nobreak:log:debuggee,..."
[[nodiscard]] SignalFilterTable parseSignalFilterSetting(std::string_view text);
// Serializes only filterable signals that differ from ElfBug defaults, merging adjacent identical rules.
[[nodiscard]] QString formatSignalFilterSetting(const SignalFilterTable & filters);
