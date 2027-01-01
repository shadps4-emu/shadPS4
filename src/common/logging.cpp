// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: 2014 Citra Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// SPDX-FileCopyrightText: Copyright 2026-2027 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <limits>
#include <mutex>
#include <optional>
#include <string>
#include <system_error>
#include <fmt/format.h>

#ifdef _WIN32
#include <share.h>
#include <windows.h>
#endif

#include "common/logging.h"
#include "common/path_util.h"
#include "common/thread.h"
#include "common/types.h"
#include "core/emulator_settings.h"

namespace Common::Log {

constinit Filter g_filter{Level::Trace};

namespace {

struct Entry {
    Class log_class;
    Level log_level;
    const char* filename;
    const char* function;
    unsigned int line_num;
};

const char* GetLogClassName(Class log_class) {
    switch (log_class) {
#define CLS(x)                                                                                     \
    case Class::x:                                                                                 \
        return #x;
#define SUB(x, y)                                                                                  \
    case Class::x##_##y:                                                                           \
        return #x "." #y;
#include "common/log_classes.inc"
#undef SUB
#undef CLS
    default:
        return "?";
    }
}

const char* GetLevelName(Level log_level) {
    switch (log_level) {
#define LVL(x)                                                                                     \
    case Level::x:                                                                                 \
        return #x;
        LVL(Trace)
        LVL(Debug)
        LVL(Info)
        LVL(Warning)
        LVL(Error)
        LVL(Critical)
        LVL(Off)
#undef LVL
    default:
        return "?";
    }
}

void FormatLogMessage(fmt::memory_buffer& out, const Entry& entry, fmt::string_view format,
                      fmt::format_args args) {
    const std::string_view path = entry.filename;
    const std::string_view function = entry.function;
    fmt::format_to(fmt::appender(out),
                   "[{}] <{}> ({}) {}:{} {}: ", GetLogClassName(entry.log_class),
                   GetLevelName(entry.log_level), Common::GetCurrentThreadName(),
                   path.substr(path.find_last_of("/\\") + 1), entry.line_num,
                   function == "operator()" ? "lambda" : function);
    fmt::vformat_to(fmt::appender(out), format, args);
    out.push_back('\n');
}

std::optional<Level> GetLevelByName(std::string_view name) {
    const auto equals = [name](std::string_view other) {
        return std::ranges::equal(name, other, [](unsigned char a, unsigned char b) {
            return std::tolower(a) == std::tolower(b);
        });
    };
    for (u32 i = 0; i <= static_cast<u32>(Level::Off); ++i) {
        if (equals(GetLevelName(static_cast<Level>(i)))) {
            return static_cast<Level>(i);
        }
    }
    if (equals("warn")) {
        return Level::Warning;
    }
    if (equals("err")) {
        return Level::Error;
    }
    return std::nullopt;
}

std::optional<Class> GetClassByName(std::string_view name) {
    for (u32 i = 0; i < static_cast<u32>(Class::Count); ++i) {
        if (name == GetLogClassName(static_cast<Class>(i))) {
            return static_cast<Class>(i);
        }
    }
    return std::nullopt;
}

void ParseFilterRule(Filter& instance, std::string_view rule) {
    const auto separator = rule.find(':');
    if (separator == std::string_view::npos) {
        LOG_ERROR(Log, "Invalid log filter. Must specify a log level after `:`: {}", rule);
        return;
    }
    const auto level = GetLevelByName(rule.substr(separator + 1));
    if (!level) {
        LOG_ERROR(Log, "Unknown log level in filter: {}", rule);
        return;
    }
    const auto class_name = rule.substr(0, separator);
    if (class_name == "*") {
        instance.class_levels.fill(*level);
        return;
    }
    const auto log_class = GetClassByName(class_name);
    if (!log_class) {
        LOG_ERROR(Log, "Unknown log class in filter: {}", rule);
        return;
    }
    instance.SetClassLevel(*log_class, *level);
}

/// Lines passed to backends end in '\n'.
struct Backend {
    virtual ~Backend() noexcept = default;
    virtual void Write(Level level, std::string_view line) noexcept = 0;
    virtual void Flush() noexcept = 0;
};

struct ColorConsoleBackend final : public Backend {
#ifdef _WIN32
    ColorConsoleBackend() noexcept {
        console_handle = GetStdHandle(STD_OUTPUT_HANDLE);
        is_console = GetConsoleScreenBufferInfo(console_handle, &original_info) != 0;
    }

    void Write(Level level, std::string_view line) noexcept override {
        if (!is_console) {
            std::fwrite(line.data(), 1, line.size(), stdout);
            return;
        }
        const WORD color = [level]() -> WORD {
            switch (level) {
            case Level::Debug:
                return FOREGROUND_GREEN | FOREGROUND_BLUE;
            case Level::Info:
                return FOREGROUND_RED | FOREGROUND_GREEN | FOREGROUND_BLUE;
            case Level::Warning:
                return FOREGROUND_RED | FOREGROUND_GREEN | FOREGROUND_INTENSITY;
            case Level::Error:
                return FOREGROUND_RED | FOREGROUND_INTENSITY;
            case Level::Critical:
                return FOREGROUND_RED | FOREGROUND_BLUE | FOREGROUND_INTENSITY;
            default:
                return FOREGROUND_INTENSITY;
            }
        }();
        // The console color is shared by all threads.
        std::scoped_lock lock{color_mutex};
        SetConsoleTextAttribute(console_handle,
                                static_cast<WORD>((original_info.wAttributes & 0xfff0) | color));
        std::fwrite(line.data(), 1, line.size(), stdout);
        // Flush while the color is still set.
        std::fflush(stdout);
        SetConsoleTextAttribute(console_handle, original_info.wAttributes);
    }

    CONSOLE_SCREEN_BUFFER_INFO original_info{};
    HANDLE console_handle{INVALID_HANDLE_VALUE};
    bool is_console{};
    std::mutex color_mutex;
#else
    void Write(Level level, std::string_view line) noexcept override {
        const std::string_view color = [level] {
            switch (level) {
            case Level::Debug:
                return "\x1b[0;36m";
            case Level::Info:
                return "\x1b[0;37m";
            case Level::Warning:
                return "\x1b[1;33m";
            case Level::Error:
                return "\x1b[1;31m";
            case Level::Critical:
                return "\x1b[1;35m";
            default:
                return "\x1b[1;30m";
            }
        }();
        // A single write per line keeps lines of different threads from mixing.
        fmt::memory_buffer colored;
        colored.append(color);
        colored.append(line.substr(0, line.size() - 1));
        colored.append(std::string_view{"\x1b[m\n"});
        std::fwrite(colored.data(), 1, colored.size(), stdout);
    }
#endif

    void Flush() noexcept override {
        std::fflush(stdout);
    }
};

struct FileBackend final : public Backend {
    FileBackend(const std::filesystem::path& path, bool truncate, u64 write_limit_) noexcept
        : write_limit{write_limit_} {
        std::error_code ec;
        std::filesystem::create_directories(path.parent_path(), ec);
#ifdef _WIN32
        file = _wfsopen(path.c_str(), truncate ? L"w" : L"a", _SH_DENYNO);
#else
        file = std::fopen(path.c_str(), truncate ? "w" : "a");
#endif
    }

    ~FileBackend() noexcept override {
        if (file) {
            std::fclose(file);
        }
    }

    FileBackend(const FileBackend&) = delete;
    FileBackend& operator=(const FileBackend&) = delete;

    void Write(Level level, std::string_view line) noexcept override {
        if (!file || (bytes_written >= write_limit && level != Level::Critical)) {
            return;
        }
        bytes_written += std::fwrite(line.data(), 1, line.size(), file);
    }

    void Flush() noexcept override {
        if (file) {
            std::fflush(file);
        }
    }

    std::FILE* file{};
    std::atomic<u64> bytes_written{};
    u64 write_limit{};
};

#ifdef _WIN32
struct DebuggerBackend final : public Backend {
    void Write(Level, std::string_view line) noexcept override {
        if (IsDebuggerPresent()) {
            OutputDebugStringA(std::string{line}.c_str());
        }
    }

    void Flush() noexcept override {}
};
#endif

struct Config {
    bool sync{true};
    bool skip_duplicates;
    std::chrono::milliseconds max_skip_duration;
    bool use_debugger;
};

Config ReadConfig() {
    return {
        .sync = EmulatorSettings.IsLogSync(),
        .skip_duplicates = EmulatorSettings.IsLogSkipDuplicate(),
        .max_skip_duration = std::chrono::milliseconds(EmulatorSettings.GetLogMaxSkipDuration()),
#ifdef _WIN32
        .use_debugger = EmulatorSettings.GetLogType() != "wincolor",
#else
        .use_debugger = false,
#endif
    };
}

// Per thread, so that logging needs no lock. Kept trivially destructible, as threads may still log
// while they exit. Longer lines are never treated as duplicates.
struct DuplicateState {
    std::array<char, 1024> line;
    std::size_t size;
    std::chrono::steady_clock::time_point time;
    u32 skipped;
    Level level;
};

thread_local DuplicateState duplicates{};

struct Impl {
    template <typename F>
    void ForEachBackend(F&& lambda) noexcept {
#ifdef _WIN32
        if (use_debugger) {
            lambda(static_cast<Backend&>(debugger_backend));
        } else {
            lambda(static_cast<Backend&>(color_console_backend));
        }
#else
        lambda(static_cast<Backend&>(color_console_backend));
#endif
        lambda(static_cast<Backend&>(has_game_file ? *game_file : *main_file));
    }

    void Configure(const Config& config) {
        sync = config.sync;
        skip_duplicates = config.skip_duplicates;
        max_skip_duration = config.max_skip_duration;
        use_debugger = config.use_debugger;
    }

    void Submit(Level level, std::string_view line) {
        if (skip_duplicates) {
            const auto now = std::chrono::steady_clock::now();
            if (line == std::string_view{duplicates.line.data(), duplicates.size} &&
                now - duplicates.time <= max_skip_duration.load()) {
                ++duplicates.skipped;
                duplicates.level = level;
                return;
            }
            if (duplicates.skipped > 0) {
                fmt::memory_buffer notice;
                fmt::format_to(fmt::appender(notice), "Skipped {} duplicate messages..\n",
                               duplicates.skipped);
                Write(duplicates.level, {notice.data(), notice.size()});
                duplicates.skipped = 0;
            }
            duplicates.size = line.size() <= duplicates.line.size() ? line.size() : 0;
            std::copy_n(line.data(), duplicates.size, duplicates.line.data());
            duplicates.time = now;
        }
        Write(level, line);
    }

    void Write(Level level, std::string_view line) {
        const bool flush = sync || level >= flush_level;
        ForEachBackend([&](Backend& backend) {
            backend.Write(level, line);
            if (flush) {
                backend.Flush();
            }
        });
    }

    std::atomic_bool sync{true};
    std::atomic_bool skip_duplicates{false};
    std::atomic<std::chrono::milliseconds> max_skip_duration{};
    std::atomic_bool use_debugger{false};
    std::atomic<Level> flush_level{Level::Error};
    ColorConsoleBackend color_console_backend{};
#ifdef _WIN32
    DebuggerBackend debugger_backend{};
#endif
    // The files stay open while the logger runs, since any thread may be writing to them.
    std::optional<FileBackend> main_file;
    std::optional<FileBackend> game_file;
    std::atomic_bool has_game_file{false};
};

std::optional<Impl> logging_instance{};
std::atomic_bool is_running{false};

} // Anonymous namespace

void Filter::ParseFilterString(std::string_view filter_view) {
    while (!filter_view.empty()) {
        const auto end = filter_view.find(' ');
        const auto clause = filter_view.substr(0, end);
        if (!clause.empty()) {
            ParseFilterRule(*this, clause);
        }
        filter_view.remove_prefix(end == std::string_view::npos ? filter_view.size() : end + 1);
    }
}

void Initialize(std::string_view filename) {
    static std::once_flag already_registered;
    std::call_once(already_registered, [] {
        std::atexit(Stop);
        std::at_quick_exit(Flush);
    });

    const auto config = ReadConfig();
    const auto path = FS::GetUserPath(FS::PathType::LogDir) / filename;
    if (!logging_instance) {
        logging_instance.emplace();
    }

    is_running = false;
    g_filter = Filter{Level::Trace};
    logging_instance->Configure(config);
    logging_instance->flush_level = Level::Error;
    logging_instance->has_game_file = false;
    logging_instance->game_file.reset();
    logging_instance->main_file.emplace(path, false, std::numeric_limits<u64>::max());
    is_running = true;
}

void Switch(std::string_view filename, bool append_log) {
    if (!is_running) {
        return;
    }
    UpdateLogLevels(EmulatorSettings.GetLogFilter());
    UpdateLogFlushLevel(EmulatorSettings.GetLogFlushLevel());

    const auto config = ReadConfig();
    const u64 write_limit = EmulatorSettings.GetLogSizeLimit();
    const bool truncate = !(append_log || EmulatorSettings.IsLogAppend());
    const auto path = FS::GetUserPath(FS::PathType::LogDir) / filename;

    logging_instance->Configure(config);
    if (logging_instance->has_game_file) {
        return;
    }
    if (!logging_instance->game_file.emplace(path, truncate, write_limit).file) {
        LOG_ERROR(Log, "Failed to open log file {}", filename);
        return;
    }
    logging_instance->main_file->Flush();
    logging_instance->has_game_file = true;
}

void Stop() {
    if (is_running.exchange(false)) {
        logging_instance->ForEachBackend([](Backend& backend) { backend.Flush(); });
    }
}

void Flush() {
    if (logging_instance && logging_instance->main_file) {
        logging_instance->ForEachBackend([](Backend& backend) { backend.Flush(); });
    }
}

void UpdateLogLevels(std::string_view log_filter) {
    if (!EmulatorSettings.IsLogEnable()) {
        g_filter = Filter{Level::Off};
        return;
    }
    Filter filter{Level::Info};
    filter.ParseFilterString(log_filter);
    g_filter = filter;
}

void UpdateLogFlushLevel(std::string_view log_flush_level) {
    auto level = GetLevelByName(log_flush_level);
    if (!level) {
        if (!log_flush_level.empty()) {
            LOG_ERROR(Log, "Unknown log flush level: {}", log_flush_level);
        }
        level = Level::Error;
    }
    if (!logging_instance) {
        return;
    }
    logging_instance->flush_level = *level;
}

void FmtLogMessageImpl(Class log_class, Level log_level, const char* filename,
                       unsigned int line_num, const char* function, fmt::string_view format,
                       fmt::format_args args) {
    if (!is_running || !IsMessageEnabled(log_class, log_level)) {
        return;
    }
    const Entry entry{
        .log_class = log_class,
        .log_level = log_level,
        .filename = filename,
        .function = function,
        .line_num = line_num,
    };
    fmt::memory_buffer message;
    FormatLogMessage(message, entry, format, args);

    logging_instance->Submit(log_level, {message.data(), message.size()});
}

} // namespace Common::Log
