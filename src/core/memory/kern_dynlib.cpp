// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <string_view>
#include <fmt/format.h>
#include "common/logging/log.h"
#include "core/libraries/kernel/orbis_error.h"
#include "core/memory/dynlib.h"
#include "core/memory/kern_dynlib.h"

namespace Core {

s32 SysDynlibDlsym(Proc& process, s32 handle, const char* symbol, void** address) {
    auto& dl = process.p_dynlib;
    if (!address) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    *address = nullptr;
    if (!symbol) {
        return ORBIS_KERNEL_ERROR_EFAULT;
    }
    if (!dl.libprogram || dl.libprogram->dynamic.empty()) {
        return ORBIS_KERNEL_ERROR_EPERM;
    }

    std::array<char, 0xa00> name;
    size_t length = 0;
    for (; length < name.size(); ++length) {
        name[length] = symbol[length];
        if (name[length] == '\0') {
            break;
        }
    }
    if (length == name.size()) {
        return ORBIS_KERNEL_ERROR_ENAMETOOLONG;
    }

    const std::string_view query{name.data(), length};
    if (handle != DynlibsInfo::LibKernelHandle && !dl.FindObjByHandle(handle)) {
        return ORBIS_KERNEL_ERROR_ESRCH;
    }
    auto* result = dl.Dlsym(handle, query);
    LOG_DEBUG(Lib_Kernel, "handle = {}, symbol = '{}', resolved = {}", handle, query,
              fmt::ptr(result));
    if (!result) {
        return ORBIS_KERNEL_ERROR_ESRCH;
    }
    *address = result;
    return ORBIS_OK;
}

} // namespace Core
