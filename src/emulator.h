// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "common/singleton.h"
#include "core/kernel/dynlib.h"
#include "input/controller.h"
#include "sdl_window.h"

namespace Core {

struct ExecveImage;
struct Proc;

std::map<s32, std::string> ExtractTrophies(std::string_view npbind_guest,
                                           std::string_view trophy_dir_guest,
                                           std::vector<std::string>* out_np_comm_ids = nullptr);

class Emulator {
public:
    Emulator();
    ~Emulator();

    void Run(std::filesystem::path file, std::vector<std::string> args = {},
             std::optional<std::filesystem::path> game_folder = {},
             std::vector<std::pair<std::filesystem::path, std::string>> mounts = {},
             std::vector<std::string> const& env_vars = {}, bool append_log = false);
    void UpdatePlayTime(const std::string_view serial);
    void Shutdown();

    /**
     * This will kill the current process and launch a new process with the same configuration
     * (using CLI args) but replacing the eboot image and guest arguments
     */
    void Restart(std::filesystem::path eboot_path, const std::vector<std::string>& guest_args = {});

    /**
     * Launches a new emulator process with the supplied CLI arguments, then terminates this
     * process. The new process waits for this one to exit before initializing.
     */
    [[noreturn]] void Relaunch(std::vector<std::string> args);

    const char* executableName;
    bool waitForDebuggerBeforeRun{false};

private:
    void LoadSystemModules(const std::string& game_serial);
    void PrepareGuestProcess(Proc& process, const ExecveImage& image, const std::string& title_id,
                             const std::string& title);

    Core::MemoryManager* memory;
    Input::GameControllers* controllers;
    std::unique_ptr<Frontend::WindowSDL> window;
    std::chrono::steady_clock::time_point start_time;
    std::jthread play_time_thread;
};

} // namespace Core
