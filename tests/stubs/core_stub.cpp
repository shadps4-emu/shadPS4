// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "emulator.h"

namespace Core {

struct Proc;

Emulator::Emulator() {}
Emulator::~Emulator() {}
void Emulator::Shutdown() {}

Proc* TryCurProc() {
    return nullptr;
}

} // namespace Core
