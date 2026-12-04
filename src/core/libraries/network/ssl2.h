// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/types.h"

namespace Libraries {
struct HleModuleDefinition;
}

namespace Libraries::Ssl2 {

struct OrbisSslData {
    char* ptr;
    u64 size;
};

struct OrbisSslCaCerts {
    OrbisSslData* certs;
    u64 num;
    void* pool;
};

void RegisterLib(HleModuleDefinition& module);
} // namespace Libraries::Ssl2