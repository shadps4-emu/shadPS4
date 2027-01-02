// SPDX-FileCopyrightText: Copyright 2024-2027 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/logging.h"
#include "core/libraries/error_codes.h"
#include "core/libraries/libs.h"
#include "disc_map.h"
#include "disc_map_codes.h"

namespace Libraries::DiscMap {

int PS4_SYSV_ABI sceDiscMapGetPackageSize(s64 fflags, int* ret1, int* ret2) {
    return ORBIS_DISC_MAP_ERROR_NO_BITMAP_INFO;
}

int PS4_SYSV_ABI sceDiscMapIsRequestOnHDD(char* path, s64 offset, s64 nbytes, int* ret) {
    return ORBIS_DISC_MAP_ERROR_NO_BITMAP_INFO;
}

int PS4_SYSV_ABI sceDiscMapRequestToBlockRangeWithoutBitmap(char* path, s64 offset, s64 nbytes,
                                                            int* flags, int* ret1, int* ret2) {
    *flags = 0;
    *ret1 = 0;
    *ret2 = 0;
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceDiscMapRequestToBlockRange(char* path, s64 offset, s64 nbytes, int* flags,
                                               int* ret1, int* ret2) {
    return ORBIS_DISC_MAP_ERROR_NO_BITMAP_INFO;
}

int PS4_SYSV_ABI sceDiscMapCountBlocksOnHDD() {
    return ORBIS_DISC_MAP_ERROR_NO_BITMAP_INFO;
}

void RegisterLib(HleModuleDefinition& module) {
    auto& lib = module.AddLibrary("libSceDiscMap", 1, "libSceDiscMap");
    lib.Export<&sceDiscMapGetPackageSize>("fl1eoDnwQ4s");
    lib.Export<&sceDiscMapIsRequestOnHDD>("lbQKqsERhtE");
    lib.Export<&sceDiscMapRequestToBlockRangeWithoutBitmap>("fJgP+wqifno");
    lib.Export<&sceDiscMapRequestToBlockRange>("ioKMruft1ek");
    lib.Export<&sceDiscMapCountBlocksOnHDD>("5+vOlukvkfg");
};

} // namespace Libraries::DiscMap
