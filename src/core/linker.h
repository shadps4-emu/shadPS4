// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>
#include <vector>
#include "common/types.h"
#include "core/libraries/kernel/threads.h"
#include "core/loader/symbols_resolver.h"
#include "core/memory/dynlib.h"

namespace Core {

class MemoryManager;

using ExitFunc = PS4_SYSV_ABI void (*)();

struct EntryParams {
    int argc;
    u32 padding;
    const char* argv[41];
    VAddr entry_addr;
};

class Linker {
public:
    explicit Linker();
    ~Linker();

    Loader::SymbolsResolver& GetHLESymbols() {
        return m_hle_symbols;
    }

    void SetHeapAPI(void* func[]);
    void LoadLibcInternal();
    void Execute(const std::vector<std::string>& args = {});
    void DebugDump();

private:
    MemoryManager* memory;
    Libraries::Kernel::Thread main_thread{Libraries::Kernel::ThrStackInitial};
    Loader::SymbolsResolver m_hle_symbols{};
};

} // namespace Core
