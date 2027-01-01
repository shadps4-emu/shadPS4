// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: 2014 Citra Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// SPDX-FileCopyrightText: Copyright 2026-2027 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <fmt/base.h>

namespace Common::Log {

enum class Level : std::uint8_t {
    Trace,
    Debug,
    Info,
    Warning,
    Error,
    Critical,
    Off,
};

enum class Class : std::uint8_t {
#define CLS(A) A,
#define SUB(A, B) A##_##B,
#include "common/log_classes.inc"
#undef SUB
#undef CLS
    Count,
};

/// Minimum level of each log class.
struct Filter {
    constexpr explicit Filter(Level level = Level::Info) {
        class_levels.fill(level);
    }

    void SetClassLevel(Class log_class, Level level) {
        class_levels[static_cast<std::size_t>(log_class)] = level;
    }

    /// Applies space-separated `<class>:<level>` rules from left to right; `*` means every class.
    void ParseFilterString(std::string_view filter_view);

    [[nodiscard]] bool CheckMessage(Class log_class, Level level) const {
        return level >= class_levels[static_cast<std::size_t>(log_class)];
    }

    std::array<Level, static_cast<std::size_t>(Class::Count)> class_levels{};
};

extern Filter g_filter;

[[nodiscard]] inline bool IsMessageEnabled(Class log_class, Level log_level) {
    return g_filter.CheckMessage(log_class, log_level);
}

void Initialize(std::string_view filename);

/// Applies the game's log settings and moves the file output to `filename`.
void Switch(std::string_view filename, bool append_log);

void Stop();

void Flush();

void UpdateLogLevels(std::string_view log_filter);
void UpdateLogFlushLevel(std::string_view log_flush_level);

void FmtLogMessageImpl(Class log_class, Level log_level, const char* filename,
                       unsigned int line_num, const char* function, fmt::string_view format,
                       fmt::format_args args);

template <typename... Args>
void FmtLogMessage(Class log_class, Level log_level, const char* filename, unsigned int line_num,
                   const char* function, fmt::format_string<Args...> format, Args&&... args) {
    FmtLogMessageImpl(log_class, log_level, filename, line_num, function, format,
                      fmt::make_format_args(args...));
}

} // namespace Common::Log

#define LOG_GENERIC(log_class, log_level, ...)                                                     \
    do {                                                                                           \
        if (::Common::Log::IsMessageEnabled(::Common::Log::Class::log_class, log_level)) {         \
            ::Common::Log::FmtLogMessage(::Common::Log::Class::log_class, log_level, __FILE__,     \
                                         __LINE__, __func__, __VA_ARGS__);                         \
        }                                                                                          \
    } while (false)

#ifdef NDEBUG
#define LOG_TRACE(log_class, ...) (void(0))
#else
#define LOG_TRACE(log_class, ...) LOG_GENERIC(log_class, ::Common::Log::Level::Trace, __VA_ARGS__)
#endif

#define LOG_DEBUG(log_class, ...) LOG_GENERIC(log_class, ::Common::Log::Level::Debug, __VA_ARGS__)
#define LOG_INFO(log_class, ...) LOG_GENERIC(log_class, ::Common::Log::Level::Info, __VA_ARGS__)
#define LOG_WARNING(log_class, ...)                                                                \
    LOG_GENERIC(log_class, ::Common::Log::Level::Warning, __VA_ARGS__)
#define LOG_ERROR(log_class, ...) LOG_GENERIC(log_class, ::Common::Log::Level::Error, __VA_ARGS__)
#define LOG_CRITICAL(log_class, ...)                                                               \
    LOG_GENERIC(log_class, ::Common::Log::Level::Critical, __VA_ARGS__)
