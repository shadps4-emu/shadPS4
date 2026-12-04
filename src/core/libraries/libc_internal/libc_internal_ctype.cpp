// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>

#include "common/types.h"
#include "core/libraries/libs.h"
#include "libc_internal_ctype.h"

namespace Libraries::LibcInternal {

namespace {

// The retail libc keeps its character tables for the "C" locale as arrays of 257 shorts. The
// first entry belongs to EOF (-1) and entry c + 1 belongs to the byte c, so the pointers returned
// to the guest point at the entry for 0 and can be indexed with any value in the range [-1, 255].
constexpr size_t TableSize = 257;

// Bits used by the ctype table, taken from the table in libSceLibcInternal.
constexpr s16 FlagXDigit = 0x001; // 0-9, A-F, a-f
constexpr s16 FlagUpper = 0x002;  // A-Z
constexpr s16 FlagSpace = 0x004;  // ' '
constexpr s16 FlagPunct = 0x008;  // printable characters that are neither alphanumeric nor ' '
constexpr s16 FlagLower = 0x010;  // a-z
constexpr s16 FlagDigit = 0x020;  // 0-9
constexpr s16 FlagCtrlWs = 0x040; // \t, \n, \v, \f, \r
constexpr s16 FlagCtrl = 0x080;   // 0x00-0x1f, 0x7f
constexpr s16 FlagTab = 0x400;    // \t only

constexpr bool IsDigit(int c) {
    return c >= '0' && c <= '9';
}

constexpr bool IsUpper(int c) {
    return c >= 'A' && c <= 'Z';
}

constexpr bool IsLower(int c) {
    return c >= 'a' && c <= 'z';
}

constexpr std::array<s16, TableSize> MakeCtypeTable() {
    std::array<s16, TableSize> table{}; // EOF stays 0
    for (int c = 0; c < 256; c++) {
        s16 flags = 0;
        if (c < 0x20 || c == 0x7f) {
            flags |= FlagCtrl;
        }
        if (c >= '\t' && c <= '\r') {
            flags |= FlagCtrlWs;
        }
        if (c == '\t') {
            flags |= FlagTab;
        }
        if (c == ' ') {
            flags |= FlagSpace;
        }
        if (IsDigit(c)) {
            flags |= FlagDigit | FlagXDigit;
        }
        if (IsUpper(c)) {
            flags |= FlagUpper;
        }
        if (IsLower(c)) {
            flags |= FlagLower;
        }
        if ((c >= 'A' && c <= 'F') || (c >= 'a' && c <= 'f')) {
            flags |= FlagXDigit;
        }
        if (c > ' ' && c < 0x7f && !IsDigit(c) && !IsUpper(c) && !IsLower(c)) {
            flags |= FlagPunct;
        }
        table[c + 1] = flags;
    }
    return table;
}

constexpr std::array<s16, TableSize> MakeCaseTable(bool to_upper) {
    std::array<s16, TableSize> table{};
    table[0] = -1; // EOF maps to EOF
    for (int c = 0; c < 256; c++) {
        int mapped = c;
        if (to_upper && IsLower(c)) {
            mapped = c - 'a' + 'A';
        } else if (!to_upper && IsUpper(c)) {
            mapped = c - 'A' + 'a';
        }
        table[c + 1] = static_cast<s16>(mapped);
    }
    return table;
}

constexpr std::array<s16, TableSize> CtypeTable = MakeCtypeTable();
constexpr std::array<s16, TableSize> ToLowerTable = MakeCaseTable(false);
constexpr std::array<s16, TableSize> ToUpperTable = MakeCaseTable(true);

} // namespace

const s16* PS4_SYSV_ABI internal__Getpctype() {
    return &CtypeTable[1];
}

const s16* PS4_SYSV_ABI internal__Getptolower() {
    return &ToLowerTable[1];
}

const s16* PS4_SYSV_ABI internal__Getptoupper() {
    return &ToUpperTable[1];
}

void RegisterlibSceLibcInternalCtype(Core::Loader::SymbolsResolver* sym) {
    LIB_FUNCTION("sUP1hBaouOw", "libSceLibcInternal", 1, "libSceLibcInternal", internal__Getpctype);
    LIB_FUNCTION("1uJgoVq3bQU", "libSceLibcInternal", 1, "libSceLibcInternal",
                 internal__Getptolower);
    LIB_FUNCTION("rcQCUr0EaRU", "libSceLibcInternal", 1, "libSceLibcInternal",
                 internal__Getptoupper);
}

} // namespace Libraries::LibcInternal
