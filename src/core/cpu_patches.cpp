// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <bitset>
#include <climits>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <shared_mutex>
#include <unordered_set>
#include <vector>
#include <Zydis/Zydis.h>
#include <cmrc/cmrc.hpp>
#include <fmt/format.h>
#include <xbyak/xbyak.h>
#include <xbyak/xbyak_util.h>
#include <zstd.h>
#include "common/alignment.h"
#include "common/arch.h"
#include "common/assert.h"
#include "common/decoder.h"
#include "common/native_clock.h"
#include "common/rdtsc.h"
#include "common/scope_exit.h"
#include "common/signal_context.h"
#include "common/types.h"
#include "common/uint128.h"
#include "core/kernel/kernel.h"
#include "core/kernel/process.h"
#include "core/kernel/syscalls.h"
#include "core/libraries/kernel/process.h"
#include "core/libraries/kernel/threads/pthread.h"
#include "core/libraries/kernel/time.h"
#include "core/signals.h"
#include "core/thread.h"
#include "core/tls.h"
#include "cpu_patches.h"

#ifdef _WIN32
#include <windows.h>
#else
#if defined(__FreeBSD__)
#include <machine/npx.h>
#endif
#include <pthread.h>
#include <sys/ucontext.h>
#endif

CMRC_DECLARE(res);

using namespace Xbyak::util;

namespace Core {

constexpr static u64 rcp_index_table_size = 1u << 21;
static bool rcp_index_tables_initialized = false;
// VGATHER used in our RCP packing reads 32-bit elements, as there's no 8-bit read alternative
// To ensure that the page right after rcp_index_table is readable and won't fault, we add 3 bytes
// to the array size
static std::array<u8, rcp_index_table_size + 3> rcp_index_table{};
static std::array<u8, rcp_index_table_size + 3> rsqrt_index_table{};
constexpr static std::array rcp_xor_values = {
    0x00000000, 0x00001000, 0x00000800, 0x00001800, 0x00003000, 0x00007000,
    0x00003800, 0x00007800, 0x0000f800, 0x0000f000, 0x0007f800, 0x0003f800,
    0x000ff000, 0x0001f000, 0x001ff800, 0x0001f800, 0x000ff800};
constexpr static std::array rsqrt_xor_values = {
    0x00000000, 0x00000800, 0x00001800, 0x00001000, 0x00007000, 0x00003000, 0x0000f000, 0x00003800,
    0x00007800, 0x0003f800, 0x0000f800, 0x0001f800, 0x0001f000, 0x0007f000, 0x0003f000, 0x000ff000,
    0x000ff800, 0x0007f800, 0x001ff800, 0x003ff800, 0x001ff000, 0x007ff800};

static bool InitializeIndexTables() {
    if (rcp_index_tables_initialized) {
        return true;
    }
    const auto rcp_file =
        cmrc::res::get_filesystem().open("src/resources/amd_rcp_index_table.bin.zstd");
    const size_t rcp_size = ZSTD_decompress(rcp_index_table.data(), rcp_index_table_size,
                                            rcp_file.begin(), rcp_file.size());
    if (ZSTD_isError(rcp_size) || rcp_size != rcp_index_table_size) {
        LOG_WARNING(Core, "Failed to decompress AMD RCP index table");
        return false;
    }
    const auto rsqrt_file =
        cmrc::res::get_filesystem().open("src/resources/amd_rsqrt_index_table.bin.zstd");
    const size_t rsqrt_size = ZSTD_decompress(rsqrt_index_table.data(), rcp_index_table_size,
                                              rsqrt_file.begin(), rsqrt_file.size());
    if (ZSTD_isError(rsqrt_size) || rsqrt_size != rcp_index_table_size) {
        LOG_WARNING(Core, "Failed to decompress AMD RSQRT index table");
        return false;
    }
    rcp_index_tables_initialized = true;
    return true;
}

static Xbyak::Reg ZydisToXbyakRegister(const ZydisRegister reg) {
    if (reg >= ZYDIS_REGISTER_EAX && reg <= ZYDIS_REGISTER_R15D) {
        return Xbyak::Reg32(reg - ZYDIS_REGISTER_EAX + Xbyak::Operand::EAX);
    }
    if (reg >= ZYDIS_REGISTER_RAX && reg <= ZYDIS_REGISTER_R15) {
        return Xbyak::Reg64(reg - ZYDIS_REGISTER_RAX + Xbyak::Operand::RAX);
    }
    if (reg >= ZYDIS_REGISTER_XMM0 && reg <= ZYDIS_REGISTER_XMM31) {
        return Xbyak::Xmm(reg - ZYDIS_REGISTER_XMM0 + xmm0.getIdx());
    }
    if (reg >= ZYDIS_REGISTER_YMM0 && reg <= ZYDIS_REGISTER_YMM31) {
        return Xbyak::Ymm(reg - ZYDIS_REGISTER_YMM0 + ymm0.getIdx());
    }
    UNREACHABLE_MSG("Unsupported register: {}", static_cast<u32>(reg));
}

static Xbyak::Reg ZydisToXbyakRegisterOperand(const ZydisDecodedOperand& operand) {
    ASSERT_MSG(operand.type == ZYDIS_OPERAND_TYPE_REGISTER,
               "Expected register operand, got type: {}", static_cast<u32>(operand.type));

    return ZydisToXbyakRegister(operand.reg.value);
}

static Xbyak::Address ZydisToXbyakMemoryOperand(void* address,
                                                const ZydisDecodedInstruction& instruction,
                                                const ZydisDecodedOperand& operand) {
    ASSERT_MSG(operand.type == ZYDIS_OPERAND_TYPE_MEMORY, "Expected memory operand, got type: {}",
               static_cast<u32>(operand.type));

    if (operand.mem.base == ZYDIS_REGISTER_RIP || operand.mem.base == ZYDIS_REGISTER_EIP) {
        ZyanU64 target{};
        ASSERT(ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&instruction, &operand,
                                                     reinterpret_cast<ZyanU64>(address), &target)));
        return ptr[rip + reinterpret_cast<const void*>(target)];
    }

    Xbyak::RegExp expression{};
    if (operand.mem.base != ZYDIS_REGISTER_NONE) {
        expression = expression + ZydisToXbyakRegister(operand.mem.base);
    }
    if (operand.mem.index != ZYDIS_REGISTER_NONE) {
        if (operand.mem.scale != 0) {
            expression = expression + ZydisToXbyakRegister(operand.mem.index) * operand.mem.scale;
        } else {
            expression = expression + ZydisToXbyakRegister(operand.mem.index);
        }
    }
    if (operand.mem.disp.size != 0 && operand.mem.disp.value != 0) {
        expression = expression + operand.mem.disp.value;
    }

    return ptr[expression];
}

#if defined(__APPLE__)
static bool FilterAppleTcbAccess(const ZydisDecodedOperand* operands) {
    const auto& dst_op = operands[0];
    const auto& src_op = operands[1];

    return src_op.type == ZYDIS_OPERAND_TYPE_MEMORY && src_op.mem.segment == ZYDIS_REGISTER_FS &&
           src_op.mem.base == ZYDIS_REGISTER_NONE && src_op.mem.index == ZYDIS_REGISTER_NONE &&
           src_op.mem.disp.value > 0 && src_op.mem.disp.value < sizeof(Core::Tcb) &&
           dst_op.type == ZYDIS_OPERAND_TYPE_REGISTER && dst_op.reg.value >= ZYDIS_REGISTER_RAX &&
           dst_op.reg.value <= ZYDIS_REGISTER_R15;
}

static void GenerateAppleTcbAccess(void*, const ZydisDecodedInstruction&,
                                   const ZydisDecodedOperand* operands, Xbyak::CodeGenerator& c) {
    const auto dst = ZydisToXbyakRegisterOperand(operands[0]);
    const auto offset = static_cast<int>(operands[1].mem.disp.value);
    c.putSeg(fs);
    c.mov(dst, qword[Xbyak::RegExp{}]);
    c.mov(dst, qword[dst + offset]);
}
#endif

static bool FilterTcbAccess(const ZydisDecodedOperand* operands) {
    const auto& dst_op = operands[0];
    const auto& src_op = operands[1];

    // Patch only 'mov (64-bit register), fs:[0]'
    return src_op.type == ZYDIS_OPERAND_TYPE_MEMORY && src_op.mem.segment == ZYDIS_REGISTER_FS &&
           src_op.mem.base == ZYDIS_REGISTER_NONE && src_op.mem.index == ZYDIS_REGISTER_NONE &&
           src_op.mem.disp.value < sizeof(Core::Tcb) && dst_op.reg.value >= ZYDIS_REGISTER_RAX &&
           dst_op.reg.value <= ZYDIS_REGISTER_R15;
}

#if defined(_WIN32)
static void RetrieveTcbPointer(Xbyak::Reg dst, Xbyak::CodeGenerator& c, ZyanI64 offset) {
    // The following logic is based on the Kernel32.dll asm of TlsGetValue
    static constexpr u32 TlsSlotsOffset = 0x1480;
    static constexpr u32 TlsExpansionSlotsOffset = 0x1780;
    static constexpr u32 TlsMinimumAvailable = 64;

    const auto slot = GetTcbKey();

    // Load the pointer to the table of TLS slots.
    c.putSeg(gs);
    if (slot < TlsMinimumAvailable) {
        // Load the pointer to TLS slots.
        c.mov(dst, ptr[reinterpret_cast<void*>(TlsSlotsOffset + slot * sizeof(LPVOID))]);
    } else {
        const u32 tls_index = slot - TlsMinimumAvailable;

        // Load the pointer to the table of TLS expansion slots.
        c.mov(dst, ptr[reinterpret_cast<void*>(TlsExpansionSlotsOffset)]);
        // Load the pointer to our buffer.
        c.mov(dst, qword[dst + tls_index * sizeof(LPVOID)]);
    }
    if (offset > 0) {
        // TCB starts with a pointer to self. Dereference this to get the correct data.
        c.mov(dst, qword[dst + offset]);
    }
}
#endif

static void GenerateTcbAccess(void* address, const ZydisDecodedInstruction& instruction,
                              const ZydisDecodedOperand* operands, Xbyak::CodeGenerator& c) {
    const auto dst = ZydisToXbyakRegisterOperand(operands[0]);

#if defined(_WIN32)
    RetrieveTcbPointer(dst, c, operands[1].mem.disp.value);
#else
    const auto src = ZydisToXbyakMemoryOperand(address, instruction, operands[1]);

    // Replace fs read with gs read.
    c.putSeg(gs);
    c.mov(dst, src);
#endif
}

static void GenerateTcbCompare(void* address, const ZydisDecodedInstruction& instruction,
                               const ZydisDecodedOperand* operands, Xbyak::CodeGenerator& c) {
    const auto dst = ZydisToXbyakRegisterOperand(operands[0]);

#if defined(_WIN32)
    // Prepare a scratch register. Use rax where possible, rbx if rax is in use.
    const Xbyak::Reg64 scratch = operands[0].reg.value == ZYDIS_REGISTER_RAX ? rbx : rax;

    // Set rsp to before red zone and save scratch register
    c.lea(rsp, ptr[rsp - 128]);
    c.push(scratch);

    // Retrieve value from TCB and store it in the scratch register
    RetrieveTcbPointer(scratch, c, operands[1].mem.disp.value);

    // Perform compare op
    c.cmp(dst, scratch);

    // Restore registers
    c.pop(scratch);
    c.lea(rsp, ptr[rsp + 128]);
#else
    const auto src = ZydisToXbyakMemoryOperand(address, instruction, operands[1]);

    // Replace fs compare with gs compare.
    c.putSeg(gs);
    c.cmp(dst, src);
#endif
}

static void GenerateTcbExclusiveOr(void* address, const ZydisDecodedInstruction& instruction,
                                   const ZydisDecodedOperand* operands, Xbyak::CodeGenerator& c) {
    const auto dst = ZydisToXbyakRegisterOperand(operands[0]);

#if defined(_WIN32)
    // Prepare a scratch register. Use rax where possible, rbx if rax is in use.
    const Xbyak::Reg64 scratch = operands[0].reg.value == ZYDIS_REGISTER_RAX ? rbx : rax;

    // Set rsp to before red zone and save scratch register
    c.lea(rsp, ptr[rsp - 128]);
    c.push(scratch);

    // Retrieve value from TCB and store it in the scratch register
    RetrieveTcbPointer(scratch, c, operands[1].mem.disp.value);

    // Perform xor
    c.xor_(dst, scratch);

    // Restore registers
    c.pop(scratch);
    c.lea(rsp, ptr[rsp + 128]);
#else
    const auto src = ZydisToXbyakMemoryOperand(address, instruction, operands[1]);

    // Replace fs xor with gs xor.
    c.putSeg(gs);
    c.xor_(dst, src);
#endif
}

static bool FilterNoSSE4a(const ZydisDecodedOperand*) {
    Cpu cpu;
    return !cpu.has(Cpu::tSSE4a);
}

static bool FilterIntelCPU(const ZydisDecodedOperand*) {
#if defined(__APPLE__)
    // Rosetta seems to emulate the reciprocal instructions with exact Intel results
    // so we enable our reciprocal translation there too
    return true;
#endif

    Cpu cpu;
    return cpu.has(Cpu::tINTEL);
}

static void GenerateReciprocalInstruction(void* address, const ZydisDecodedInstruction& instruction,
                                          const ZydisDecodedOperand* operands,
                                          Xbyak::CodeGenerator& c, bool rsqrt, bool vex) {
    bool table_loaded = InitializeIndexTables();
    ASSERT_MSG(table_loaded, "Failed to load RCP index table");

    ASSERT_MSG(operands[0].type == ZYDIS_OPERAND_TYPE_REGISTER, "operand 0 must be a register");

    const auto dst = ZydisToXbyakRegisterOperand(operands[0]);

    ASSERT_MSG(dst.isXMM() || dst.isYMM(), "operand 0 must be an XMM or YMM register");
    bool is_src_mem = operands[1].type == ZYDIS_OPERAND_TYPE_MEMORY;

    std::array<bool, 16> taken_vecs = {};
    Xbyak::Xmm dst_reg;
    Xbyak::Xmm src_reg;

    if (!is_src_mem) {
        const auto src = ZydisToXbyakRegisterOperand(operands[1]);
        src_reg = Xbyak::Xmm(src.getKind(), src.getIdx());
        taken_vecs[src_reg.getIdx()] = true;
    }

    dst_reg = Xbyak::Xmm(dst.getKind(), dst.getIdx());
    taken_vecs[dst_reg.getIdx()] = true;

    const Xbyak::Reg64 scratch1 = rax;
    const Xbyak::Reg64 scratch2 = rcx;
    auto it1 = std::find(taken_vecs.begin(), taken_vecs.end(), false);
    auto it2 = std::find(std::next(it1), taken_vecs.end(), false);
    auto it3 = std::find(std::next(it2), taken_vecs.end(), false);
    auto it4 = std::find(std::next(it3), taken_vecs.end(), false);
    auto it5 = std::find(std::next(it4), taken_vecs.end(), false);
    const Xbyak::Xmm xmm_scratch1 = Xbyak::Xmm(dst.getKind(), it1 - taken_vecs.begin());
    const Xbyak::Xmm xmm_scratch2 = Xbyak::Xmm(dst.getKind(), it2 - taken_vecs.begin());
    const Xbyak::Xmm xmm_scratch3 = Xbyak::Xmm(dst.getKind(), it3 - taken_vecs.begin());
    const Xbyak::Xmm src_storage = Xbyak::Xmm(dst.getKind(), it4 - taken_vecs.begin());
    const Xbyak::Xmm nan_mask = Xbyak::Xmm(dst.getKind(), it5 - taken_vecs.begin());
    const int ymm_storage = is_src_mem ? 32 * 5 : 32 * 4;

    // Set rsp to before red zone and save scratch registers
    const int rsp_disp = 128 + ymm_storage;
    c.lea(rsp, ptr[rsp - rsp_disp]);
    c.vmovups(ptr[rsp], xmm_scratch1.cvt256());
    c.vmovups(ptr[rsp + 32], xmm_scratch2.cvt256());
    c.vmovups(ptr[rsp + 64], xmm_scratch3.cvt256());
    c.vmovups(ptr[rsp + 96], nan_mask.cvt256());
    if (is_src_mem) {
        c.vmovups(ptr[rsp + 128], src_storage.cvt256());
    }
    c.pushfq();
    c.push(scratch1);
    c.push(scratch2);

    if (is_src_mem) {
        if (operands[1].mem.base == ZYDIS_REGISTER_RIP) {
            const u64 target = (u64)address + instruction.length + operands[1].mem.disp.value;
            c.mov(rax, target);
            c.vmovups(src_storage, ptr[rax]);
        } else {
            ZydisDecodedOperand operand = operands[1];
            if (operands[1].mem.base == ZYDIS_REGISTER_RSP) { // rsp can't be index
                operand.mem.disp.size = 32;
                operand.mem.disp.value += rsp_disp + 8 * 3; // Account for what we pushed
            }
            Xbyak::Address mem = ZydisToXbyakMemoryOperand(address, instruction, operand);
            c.vmovups(src_storage, mem);
        }
        src_reg = src_storage;
    }
    void* index_table = rsqrt ? rsqrt_index_table.data() : rcp_index_table.data();
    const int* xor_table = rsqrt ? rsqrt_xor_values.data() : rcp_xor_values.data();
    c.mov(scratch1, reinterpret_cast<u64>(index_table));
    c.mov(scratch2, reinterpret_cast<u64>(xor_table));
    // Find NaNs in source
    // In non-VEX forms this will zero the top elements which will make the vblendvps
    // pick from dst_reg, thus preserving the top bits
    c.vcmpunordps(nan_mask, src_reg, src_reg);
    // Set mask to all ones for the elements we'll load
    c.vpcmpeqd(xmm_scratch2, xmm_scratch2, xmm_scratch2);
    // Load indices for active elements from table
    c.vpsrld(xmm_scratch3, src_reg, 11);
    c.vgatherdps(xmm_scratch1, ptr[scratch1 + xmm_scratch3], xmm_scratch2);
    c.vpslld(xmm_scratch1, xmm_scratch1, 24);
    c.vpsrld(xmm_scratch1, xmm_scratch1, 24);
    // Load XOR values using those indices
    c.vpcmpeqd(xmm_scratch2, xmm_scratch2, xmm_scratch2); // vgather sets to zero
    c.vgatherdps(xmm_scratch3, ptr[scratch2 + xmm_scratch1 * 4], xmm_scratch2);
    if (dst_reg == src_reg) {
        // The RCP would modify our source reg so we wouldn't be able to use it for NaN merging
        c.vmovaps(xmm_scratch1, src_reg);
        src_reg = xmm_scratch1;
    }
    if (vex) {
        auto func = rsqrt ? &Xbyak::CodeGenerator::vrsqrtps : &Xbyak::CodeGenerator::vrcpps;
        (c.*func)(dst_reg, src_reg);
        c.vxorps(dst_reg, dst_reg, xmm_scratch3);
    } else {
        // Preserve top bits
        auto func = rsqrt ? &Xbyak::CodeGenerator::rsqrtps : &Xbyak::CodeGenerator::rcpps;
        (c.*func)(dst_reg, src_reg);
        c.xorps(dst_reg, xmm_scratch3);
    }
    // Merge NaNs back into dst
    c.vblendvps(dst_reg.cvt256(), dst_reg.cvt256(), src_reg.cvt256(), nan_mask);

    c.pop(scratch2);
    c.pop(scratch1);
    c.popfq();
    if (is_src_mem) {
        c.vmovups(src_storage.cvt256(), ptr[rsp + 128]);
    }
    c.vmovups(nan_mask.cvt256(), ptr[rsp + 96]);
    c.vmovups(xmm_scratch3.cvt256(), ptr[rsp + 64]);
    c.vmovups(xmm_scratch2.cvt256(), ptr[rsp + 32]);
    c.vmovups(xmm_scratch1.cvt256(), ptr[rsp]);
    c.lea(rsp, ptr[rsp + rsp_disp]);
}

static void GenerateRSQRTPS(void* address, const ZydisDecodedInstruction& instruction,
                            const ZydisDecodedOperand* operands, Xbyak::CodeGenerator& c) {
    GenerateReciprocalInstruction(address, instruction, operands, c, true, false);
}

static void GenerateVRSQRTPS(void* address, const ZydisDecodedInstruction& instruction,
                             const ZydisDecodedOperand* operands, Xbyak::CodeGenerator& c) {
    GenerateReciprocalInstruction(address, instruction, operands, c, true, true);
}

static void GenerateRCPPS(void* address, const ZydisDecodedInstruction& instruction,
                          const ZydisDecodedOperand* operands, Xbyak::CodeGenerator& c) {
    GenerateReciprocalInstruction(address, instruction, operands, c, false, false);
}

static void GenerateVRCPPS(void* address, const ZydisDecodedInstruction& instruction,
                           const ZydisDecodedOperand* operands, Xbyak::CodeGenerator& c) {
    GenerateReciprocalInstruction(address, instruction, operands, c, false, true);
}

static void GenerateEXTRQ(void* /* address */, const ZydisDecodedInstruction&,
                          const ZydisDecodedOperand* operands, Xbyak::CodeGenerator& c) {
    bool immediateForm = operands[1].type == ZYDIS_OPERAND_TYPE_IMMEDIATE &&
                         operands[2].type == ZYDIS_OPERAND_TYPE_IMMEDIATE;

    ASSERT_MSG(operands[0].type == ZYDIS_OPERAND_TYPE_REGISTER, "operand 0 must be a register");

    const auto dst = ZydisToXbyakRegisterOperand(operands[0]);

    ASSERT_MSG(dst.isXMM(), "operand 0 must be an XMM register");

    Xbyak::Xmm xmm_dst = *reinterpret_cast<const Xbyak::Xmm*>(&dst);

    if (immediateForm) {
        u8 length = operands[1].imm.value.u & 0x3F;
        u8 index = operands[2].imm.value.u & 0x3F;

        LOG_DEBUG(Core, "Patching immediate form EXTRQ, length: {}, index: {}", length, index);

        const Xbyak::Reg64 scratch1 = rax;
        const Xbyak::Reg64 scratch2 = rcx;

        // Set rsp to before red zone and save scratch registers
        c.lea(rsp, ptr[rsp - 128]);
        c.pushfq();
        c.push(scratch1);
        c.push(scratch2);

        u64 mask;
        if (length == 0) {
            length = 64; // for the check below
            mask = 0xFFFF'FFFF'FFFF'FFFF;
        } else {
            mask = (1ULL << length) - 1;
        }

        if (length + index > 64) {
            mask = 0xFFFF'FFFF'FFFF'FFFF;
        }

        // Get lower qword from xmm register
        c.vmovq(scratch1, xmm_dst);

        if (index != 0) {
            c.shr(scratch1, index);
        }

        // We need to move mask to a register because we can't use all the possible
        // immediate values with `and reg, imm32`
        c.mov(scratch2, mask);
        c.and_(scratch1, scratch2);

        // Writeback to xmm register, extrq instruction says top 64-bits are undefined but zeroed on
        // AMD CPUs
        c.vmovq(xmm_dst, scratch1);

        c.pop(scratch2);
        c.pop(scratch1);
        c.popfq();
        c.lea(rsp, ptr[rsp + 128]);
    } else {
        ASSERT_MSG(operands[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
                       operands[1].type == ZYDIS_OPERAND_TYPE_REGISTER &&
                       operands[0].reg.value >= ZYDIS_REGISTER_XMM0 &&
                       operands[0].reg.value <= ZYDIS_REGISTER_XMM15 &&
                       operands[1].reg.value >= ZYDIS_REGISTER_XMM0 &&
                       operands[1].reg.value <= ZYDIS_REGISTER_XMM15,
                   "Unexpected operand types for EXTRQ instruction");

        const auto src = ZydisToXbyakRegisterOperand(operands[1]);

        ASSERT_MSG(src.isXMM(), "operand 1 must be an XMM register");

        Xbyak::Xmm xmm_src = *reinterpret_cast<const Xbyak::Xmm*>(&src);

        const Xbyak::Reg64 scratch1 = rax;
        const Xbyak::Reg64 scratch2 = rcx;
        const Xbyak::Reg64 mask = rdx;

        Xbyak::Label length_zero, end;

        c.lea(rsp, ptr[rsp - 128]);
        c.pushfq();
        c.push(scratch1);
        c.push(scratch2);
        c.push(mask);

        // Construct the mask out of the length that resides in bottom 6 bits of source xmm
        c.vmovq(scratch1, xmm_src);
        c.mov(scratch2, scratch1);
        c.and_(scratch2, 0x3F);
        c.jz(length_zero);

        // mask = (1ULL << length) - 1
        c.mov(mask, 1);
        c.shl(mask, cl);
        c.dec(mask);
        c.jmp(end);

        c.L(length_zero);
        c.mov(mask, 0xFFFF'FFFF'FFFF'FFFF);

        c.L(end);

        // Get the shift amount and store it in scratch2
        c.shr(scratch1, 8);
        c.and_(scratch1, 0x3F);
        c.mov(scratch2, scratch1); // cl now contains the shift amount

        c.vmovq(scratch1, xmm_dst);
        c.shr(scratch1, cl);
        c.and_(scratch1, mask);
        c.vmovq(xmm_dst, scratch1);

        c.pop(mask);
        c.pop(scratch2);
        c.pop(scratch1);
        c.popfq();
        c.lea(rsp, ptr[rsp + 128]);
    }
}

static void GenerateINSERTQ(void* /* address */, const ZydisDecodedInstruction&,
                            const ZydisDecodedOperand* operands, Xbyak::CodeGenerator& c) {
    bool immediateForm = operands[2].type == ZYDIS_OPERAND_TYPE_IMMEDIATE &&
                         operands[3].type == ZYDIS_OPERAND_TYPE_IMMEDIATE;

    ASSERT_MSG(operands[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
                   operands[1].type == ZYDIS_OPERAND_TYPE_REGISTER,
               "operands 0 and 1 must be registers.");

    const auto dst = ZydisToXbyakRegisterOperand(operands[0]);
    const auto src = ZydisToXbyakRegisterOperand(operands[1]);

    ASSERT_MSG(dst.isXMM() && src.isXMM(), "operands 0 and 1 must be xmm registers.");

    Xbyak::Xmm xmm_dst = *reinterpret_cast<const Xbyak::Xmm*>(&dst);
    Xbyak::Xmm xmm_src = *reinterpret_cast<const Xbyak::Xmm*>(&src);

    if (immediateForm) {
        u8 length = operands[2].imm.value.u & 0x3F;
        u8 index = operands[3].imm.value.u & 0x3F;

        const Xbyak::Reg64 scratch1 = rax;
        const Xbyak::Reg64 scratch2 = rcx;
        const Xbyak::Reg64 mask = rdx;

        // Set rsp to before red zone and save scratch registers
        c.lea(rsp, ptr[rsp - 128]);
        c.pushfq();
        c.push(scratch1);
        c.push(scratch2);
        c.push(mask);

        u64 mask_value;
        if (length == 0) {
            length = 64; // for the check below
            mask_value = 0xFFFF'FFFF'FFFF'FFFF;
        } else {
            mask_value = (1ULL << length) - 1;
        }

        if (length + index > 64) {
            mask_value = 0xFFFF'FFFF'FFFF'FFFF;
        }

        c.vmovq(scratch1, xmm_src);
        c.vmovq(scratch2, xmm_dst);
        c.mov(mask, mask_value);

        // src &= mask
        c.and_(scratch1, mask);

        // src <<= index
        c.shl(scratch1, index);

        // dst &= ~(mask << index)
        mask_value = ~(mask_value << index);
        c.mov(mask, mask_value);
        c.and_(scratch2, mask);

        // dst |= src
        c.or_(scratch2, scratch1);

        // Insert scratch2 into low 64 bits of dst, upper 64 bits are undefined but zeroed on AMD
        // CPUs
        c.vmovq(xmm_dst, scratch2);

        c.pop(mask);
        c.pop(scratch2);
        c.pop(scratch1);
        c.popfq();
        c.lea(rsp, ptr[rsp + 128]);
    } else {
        ASSERT_MSG(operands[2].type == ZYDIS_OPERAND_TYPE_UNUSED &&
                       operands[3].type == ZYDIS_OPERAND_TYPE_UNUSED,
                   "operands 2 and 3 must be unused for register form.");

        const Xbyak::Reg64 scratch1 = rax;
        const Xbyak::Reg64 scratch2 = rcx;
        const Xbyak::Reg64 index = rdx;
        const Xbyak::Reg64 mask = rbx;

        Xbyak::Label length_zero, end;

        c.lea(rsp, ptr[rsp - 128]);
        c.pushfq();
        c.push(scratch1);
        c.push(scratch2);
        c.push(index);
        c.push(mask);

        // Get upper 64 bits of src and copy it to mask and index
        c.vpextrq(index, xmm_src, 1);
        c.mov(mask, index);

        // When length is 0, set it to 64
        c.and_(mask, 0x3F); // mask now holds the length
        c.jz(length_zero);  // Check if length is 0 and set mask to all 1s if it is

        // Create a mask out of the length
        c.mov(cl, mask.cvt8());
        c.mov(mask, 1);
        c.shl(mask, cl);
        c.dec(mask);
        c.jmp(end);

        c.L(length_zero);
        c.mov(mask, 0xFFFF'FFFF'FFFF'FFFF);

        c.L(end);
        // Get index to insert at
        c.shr(index, 8);
        c.and_(index, 0x3F);

        // src &= mask
        c.vmovq(scratch1, xmm_src);
        c.and_(scratch1, mask);

        // mask = ~(mask << index)
        c.mov(cl, index.cvt8());
        c.shl(mask, cl);
        c.not_(mask);

        // src <<= index
        c.shl(scratch1, cl);

        // dst = (dst & mask) | src
        c.vmovq(scratch2, xmm_dst);
        c.and_(scratch2, mask);
        c.or_(scratch2, scratch1);

        // Upper 64 bits are undefined in insertq but AMD CPUs zero them
        c.vmovq(xmm_dst, scratch2);

        c.pop(mask);
        c.pop(index);
        c.pop(scratch2);
        c.pop(scratch1);
        c.popfq();
        c.lea(rsp, ptr[rsp + 128]);
    }
}

static void ReplaceMOVNT(void* address, u8 rep_prefix) {
    // Find the opcode byte
    // There can be any amount of prefixes but the instruction can't be more than 15 bytes
    // And we know for sure this is a MOVNTSS/MOVNTSD
    bool found = false;
    bool rep_prefix_found = false;
    int index = 0;
    u8* ptr = reinterpret_cast<u8*>(address);
    for (int i = 0; i < 15; i++) {
        if (ptr[i] == rep_prefix) {
            rep_prefix_found = true;
        } else if (ptr[i] == 0x2B) {
            index = i;
            found = true;
            break;
        }
    }

    // Some sanity checks
    ASSERT(found);
    ASSERT(index >= 2);
    ASSERT(ptr[index - 1] == 0x0F);
    ASSERT(rep_prefix_found);

    // This turns the MOVNTSS/MOVNTSD to a MOVSS/MOVSD m, xmm
    ptr[index] = 0x11;
}

static void ReplaceMOVNTSS(void* address, const ZydisDecodedInstruction&,
                           const ZydisDecodedOperand*, Xbyak::CodeGenerator&) {
    ReplaceMOVNT(address, 0xF3);
}

static void ReplaceMOVNTSD(void* address, const ZydisDecodedInstruction&,
                           const ZydisDecodedOperand*, Xbyak::CodeGenerator&) {
    ReplaceMOVNT(address, 0xF2);
}

#if defined(__APPLE__)
// Rosetta 2 mistranslates VCMPSS with NEQ, NLT or NLE: if the destination is then reloaded by a
// full width VEX load, later scalar reads of it still return the compare mask.
static bool FilterNegatedScalarCompare(const ZydisDecodedOperand* operands) {
    // NEQ, NLT and NLE are 4 to 6, and 20 to 22 are the same predicates with bit 4 set.
    const u64 predicate = operands[3].imm.value.u & ~0x10ULL;
    return predicate >= 4 && predicate <= 6;
}

// Compares with the non-negated predicate and flips lane 0, which gives the same bits.
static void GenerateNegatedScalarCompare(void* address, const ZydisDecodedInstruction& instruction,
                                         const ZydisDecodedOperand* operands,
                                         Xbyak::CodeGenerator& c) {
    const auto dst = ZydisToXbyakRegisterOperand(operands[0]);
    const auto src1 = ZydisToXbyakRegisterOperand(operands[1]);
    const auto& xmm_dst = *reinterpret_cast<const Xbyak::Xmm*>(&dst);
    const auto& xmm_src1 = *reinterpret_cast<const Xbyak::Xmm*>(&src1);
    const u8 predicate = operands[3].imm.value.u & 3;
    if (operands[2].type == ZYDIS_OPERAND_TYPE_REGISTER) {
        c.vcmpss(xmm_dst, xmm_src1, ZydisToXbyakRegisterOperand(operands[2]), predicate);
    } else {
        c.vcmpss(xmm_dst, xmm_src1, ZydisToXbyakMemoryOperand(address, instruction, operands[2]),
                 predicate);
    }
    Xbyak::Label lane0_mask, done;
    c.vxorps(xmm_dst, xmm_dst, ptr[rip + lane0_mask]);
    c.jmp(done);
    c.L(lane0_mask);
    c.dq(0xFFFFFFFF);
    c.dq(0);
    c.L(done);
}

// Rosetta 2 crashes on page faults during VMASKMOVPS/PD execution because
// EmulateForward is unimplemented.
static bool FilterRosetta(const ZydisDecodedOperand*) {
    return true;
}

static std::tuple<Xbyak::Reg64, Xbyak::Reg64, Xbyak::Reg64> PickScratchRegisters(
    const ZydisDecodedOperand& mem_op) {
    auto GetIdx = [](ZydisRegister reg) {
        if (reg >= ZYDIS_REGISTER_EAX && reg <= ZYDIS_REGISTER_R15D)
            return reg - ZYDIS_REGISTER_EAX;
        if (reg >= ZYDIS_REGISTER_RAX && reg <= ZYDIS_REGISTER_R15)
            return reg - ZYDIS_REGISTER_RAX;
        return -1;
    };
    const int b = GetIdx(mem_op.mem.base);
    const int i = GetIdx(mem_op.mem.index);

    std::array<Xbyak::Reg64, 3> picked{rax, rcx, rdx};
    int count = 0;
    for (const auto& reg : {rax, rcx, rdx, rsi, rdi}) {
        if (reg.getIdx() != b && reg.getIdx() != i) {
            picked[count++] = reg;
            if (count == 3)
                break;
        }
    }
    return {picked[0], picked[1], picked[2]};
}

static void GenerateVMASKMOV(void* address, const ZydisDecodedInstruction& instruction,
                             const ZydisDecodedOperand* operands, Xbyak::CodeGenerator& c) {
    const bool is_double = (instruction.mnemonic == ZYDIS_MNEMONIC_VMASKMOVPD);
    const bool is_store = (operands[0].type == ZYDIS_OPERAND_TYPE_MEMORY);

    const auto& mem_op = is_store ? operands[0] : operands[2];
    const auto& mask_op = operands[1];
    const auto& reg_op = is_store ? operands[2] : operands[0];

    ASSERT_MSG(mem_op.type == ZYDIS_OPERAND_TYPE_MEMORY, "Expected memory operand");
    ASSERT_MSG(mask_op.type == ZYDIS_OPERAND_TYPE_REGISTER, "Expected mask register operand");
    ASSERT_MSG(reg_op.type == ZYDIS_OPERAND_TYPE_REGISTER, "Expected src/dst register operand");

    const auto raw_mask = ZydisToXbyakRegisterOperand(mask_op);
    const auto raw_reg = ZydisToXbyakRegisterOperand(reg_op);

    const bool is_ymm = raw_mask.isYMM() || raw_reg.isYMM();
    const int lanes = is_double ? 2 : 4;
    const int elem_size = is_double ? 8 : 4;
    const int num_elements = lanes * (is_ymm ? 2 : 1);

    const Xbyak::Xmm xmm_mask(raw_mask.getIdx());
    const Xbyak::Ymm ymm_mask(raw_mask.getIdx());
    const Xbyak::Xmm xmm_reg(raw_reg.getIdx());
    const Xbyak::Ymm ymm_reg(raw_reg.getIdx());

    auto [scratch_addr, scratch_mask, scratch_data] = PickScratchRegisters(mem_op);

    // 128 bytes Red Zone + 32 bytes vector buffer
    const u32 stack_space = 128 + 32;
    c.lea(rsp, ptr[rsp - stack_space]);
    c.pushfq();
    c.push(scratch_addr);
    c.push(scratch_mask);
    c.push(scratch_data);

    const u32 rsp_offset = stack_space + 8 * 4;

    if (mem_op.mem.base == ZYDIS_REGISTER_RIP) {
        const u64 target =
            reinterpret_cast<u64>(address) + instruction.length + mem_op.mem.disp.value;
        c.mov(scratch_addr, target);
    } else {
        ZydisDecodedOperand op = mem_op;
        if (op.mem.base == ZYDIS_REGISTER_RSP) {
            op.mem.disp.size = 32;
            op.mem.disp.value += rsp_offset;
        }
        Xbyak::Address mem = ZydisToXbyakMemoryOperand(address, instruction, op);
        c.lea(scratch_addr, mem);
    }

    if (is_double) {
        is_ymm ? c.vmovmskpd(scratch_mask.cvt32(), ymm_mask)
               : c.vmovmskpd(scratch_mask.cvt32(), xmm_mask);
    } else {
        is_ymm ? c.vmovmskps(scratch_mask.cvt32(), ymm_mask)
               : c.vmovmskps(scratch_mask.cvt32(), xmm_mask);
    }

    Xbyak::Label done;

    if (is_store) {
        if (is_ymm) {
            c.vmovups(ptr[rsp + 32], ymm_reg);
        } else {
            c.vmovups(ptr[rsp + 32], xmm_reg);
        }

        c.test(scratch_mask.cvt32(), scratch_mask.cvt32());
        c.jz(done);

        for (int i = 0; i < num_elements; ++i) {
            Xbyak::Label skip_elem;
            c.test(scratch_mask.cvt32(), 1 << i);
            c.jz(skip_elem);

            const u32 offset = i * elem_size;
            if (is_double) {
                c.mov(scratch_data, ptr[rsp + 32 + offset]);
                c.mov(ptr[scratch_addr + offset], scratch_data);
            } else {
                c.mov(scratch_data.cvt32(), ptr[rsp + 32 + offset]);
                c.mov(ptr[scratch_addr + offset], scratch_data.cvt32());
            }
            c.L(skip_elem);
        }
    } else {
        // Load: zero buffer using dst register (which will be overwritten anyway)
        if (is_ymm) {
            c.vxorps(ymm_reg, ymm_reg, ymm_reg);
            c.vmovups(ptr[rsp + 32], ymm_reg);
        } else {
            c.vxorps(xmm_reg, xmm_reg, xmm_reg);
            c.vmovups(ptr[rsp + 32], xmm_reg);
        }

        c.test(scratch_mask.cvt32(), scratch_mask.cvt32());
        c.jz(done);

        for (int i = 0; i < num_elements; ++i) {
            Xbyak::Label skip_elem;
            c.test(scratch_mask.cvt32(), 1 << i);
            c.jz(skip_elem);

            const u32 offset = i * elem_size;
            if (is_double) {
                c.mov(scratch_data, ptr[scratch_addr + offset]);
                c.mov(ptr[rsp + 32 + offset], scratch_data);
            } else {
                c.mov(scratch_data.cvt32(), ptr[scratch_addr + offset]);
                c.mov(ptr[rsp + 32 + offset], scratch_data.cvt32());
            }
            c.L(skip_elem);
        }

        c.L(done);
        if (is_ymm) {
            c.vmovups(ymm_reg, ptr[rsp + 32]);
        } else {
            c.vmovups(xmm_reg, ptr[rsp + 32]);
        }
    }

    if (is_store) {
        c.L(done);
    }

    c.pop(scratch_data);
    c.pop(scratch_mask);
    c.pop(scratch_addr);
    c.popfq();
    c.lea(rsp, ptr[rsp + stack_space]);
}
#endif

static bool FilterAlways(const ZydisDecodedOperand*) {
    return true;
}

static bool IsRdtscMnemonic(ZydisMnemonic mnemonic) {
    return mnemonic == ZYDIS_MNEMONIC_RDTSC || mnemonic == ZYDIS_MNEMONIC_RDTSCP;
}

static std::array<GuestTscScale, 2> s_guest_tsc_scales{{
    {.frac_multiplier = 0, .integer_part = 1},
    {.frac_multiplier = 0, .integer_part = 1},
}};
static std::atomic<const GuestTscScale*> s_active_guest_tsc_scale{&s_guest_tsc_scales[0]};
static_assert(std::atomic<const GuestTscScale*>::is_always_lock_free);

static void EnsureGuestTscScaleInitialized() {
    static std::once_flag flag;
    std::call_once(flag, [] { UpdateGuestTscMultiplier(); });
}

void UpdateGuestTscMultiplier() {
    static std::mutex update_mutex;
    std::unique_lock lock{update_mutex};

    const u64 guest_freq = Libraries::Kernel::sceKernelGetTscFrequency();
    const auto* kernel_clock = Libraries::Kernel::Dev::GetClock();
    const u64 host_freq = kernel_clock != nullptr ? kernel_clock->GetTscFrequency()
                                                  : Common::EstimateRDTSCFrequency();
    GuestTscScale next_scale{.frac_multiplier = 0, .integer_part = 1};
    if (host_freq != 0 && guest_freq != 0) {
        next_scale.integer_part = guest_freq / host_freq;
        next_scale.frac_multiplier =
            Common::GetFixedPoint64Factor(guest_freq % host_freq, host_freq);
    }

    const size_t next_index =
        s_active_guest_tsc_scale.load(std::memory_order_relaxed) == &s_guest_tsc_scales[0] ? 1 : 0;
    s_guest_tsc_scales[next_index] = next_scale;
    s_active_guest_tsc_scale.store(&s_guest_tsc_scales[next_index], std::memory_order_release);
}

GuestTscScale GetGuestTscScale() {
    EnsureGuestTscScaleInitialized();
    return *s_active_guest_tsc_scale.load(std::memory_order_acquire);
}

u64 ScaleHostTsc(u64 host_tsc) {
    const auto scale = GetGuestTscScale();
    return host_tsc * scale.integer_part + Common::MultiplyHigh(host_tsc, scale.frac_multiplier);
}

static void GenerateScaledGuestRdtsc(void*, const ZydisDecodedInstruction& instruction,
                                     const ZydisDecodedOperand*, Xbyak::CodeGenerator& c) {
    EnsureGuestTscScaleInitialized();
    const uintptr_t scale_ptr_addr = reinterpret_cast<uintptr_t>(&s_active_guest_tsc_scale);
    const bool is_rdtscp = instruction.mnemonic == ZYDIS_MNEMONIC_RDTSCP;
    c.lea(rsp, ptr[rsp - 128]);
    c.pushfq();
    c.push(rcx);
    if (is_rdtscp) {
        c.rdtscp();
        c.mov(qword[rsp], rcx);
    } else {
        c.rdtsc();
    }
    c.shl(rdx, 32);
    c.or_(rax, rdx);
    c.mov(rdx, scale_ptr_addr);
    c.mov(rdx, ptr[rdx]);
    c.mov(rcx, ptr[rdx + offsetof(GuestTscScale, integer_part)]);
    c.imul(rcx, rax);
    c.mul(qword[rdx + offsetof(GuestTscScale, frac_multiplier)]);
    c.add(rdx, rcx);
    c.mov(eax, edx);
    c.shr(rdx, 32);
    c.pop(rcx);
    c.popfq();
    c.lea(rsp, ptr[rsp + 128]);
}

using PatchFilter = bool (*)(const ZydisDecodedOperand*);
using InstructionGenerator = void (*)(void*, const ZydisDecodedInstruction&,
                                      const ZydisDecodedOperand*, Xbyak::CodeGenerator&);
struct PatchInfo {
    /// Filter for more granular patch conditions past just the instruction mnemonic.
    PatchFilter filter;

    /// Generator for the patch/trampoline.
    InstructionGenerator generator;

    /// Whether to use a trampoline for this patch.
    bool trampoline;
};

constexpr size_t NearJumpSize = 5;

#if defined(_WIN32)
static const bool need_tcb_trampoline = true;
#else
static const bool need_tcb_trampoline = false;
#endif

static void* GetSyscallTrampoline() {
    static Xbyak::CodeGenerator trampoline(4096);
    static std::once_flag once;
    std::call_once(once, [] {
        trampoline.lea(r11, ptr[rsp + 136]);
        trampoline.pushfq();
        trampoline.push(rcx);
        trampoline.push(r9);
        trampoline.push(r8);
        trampoline.push(r10);
        trampoline.push(rdx);
        trampoline.push(rsi);
        trampoline.push(rdi);
        trampoline.push(rax);
        trampoline.push(rcx);
        trampoline.push(r11);

        trampoline.mov(r11, rsp);
        trampoline.and_(rsp, -16);
        trampoline.sub(rsp, 272);
        trampoline.mov(qword[rsp + 256], r11);
        for (int i = 0; i < 16; ++i) {
            trampoline.movaps(ptr[rsp + i * 16], Xbyak::Xmm(i));
        }
#ifdef _WIN32
        trampoline.mov(rcx, r11);
        trampoline.sub(rsp, 32);
#else
        trampoline.mov(rdi, r11);
#endif
        trampoline.mov(rax, reinterpret_cast<uintptr_t>(&Core::DispatchGuestSyscall));
        trampoline.call(rax);
#ifdef _WIN32
        trampoline.add(rsp, 32);
#endif
        for (int i = 0; i < 16; ++i) {
            trampoline.movaps(Xbyak::Xmm(i), ptr[rsp + i * 16]);
        }
        trampoline.mov(rsp, qword[rsp + 256]);

        trampoline.add(rsp, 16);
        trampoline.pop(rax);
        trampoline.pop(rdi);
        trampoline.pop(rsi);
        trampoline.pop(rdx);
        trampoline.pop(r10);
        trampoline.pop(r8);
        trampoline.pop(r9);
        trampoline.pop(rcx);
        trampoline.popfq();
        trampoline.ret();
        trampoline.ready();
    });
    return const_cast<u8*>(trampoline.getCode());
}

static void GenerateGuestSyscall(void* address, const ZydisDecodedInstruction& instruction,
                                 const ZydisDecodedOperand*, Xbyak::CodeGenerator& c) {
    const uintptr_t after_syscall = reinterpret_cast<uintptr_t>(address) + instruction.length;
    c.lea(rsp, ptr[rsp - 128]);
    c.mov(rcx, after_syscall);
    c.mov(r11, reinterpret_cast<uintptr_t>(GetSyscallTrampoline()));
    c.call(r11);
    c.lea(rsp, ptr[rsp + 128]);
}

static bool IsInt44Instruction(const ZydisDecodedInstruction& instruction,
                               const ZydisDecodedOperand* operands) {
    return instruction.mnemonic == ZYDIS_MNEMONIC_INT && instruction.operand_count_visible >= 1 &&
           operands[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE && operands[0].imm.value.u == 0x44;
}

static bool FilterInt44(const ZydisDecodedOperand* operands) {
    return operands[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE && operands[0].imm.value.u == 0x44;
}

static void GenerateGuestInt44(void*, const ZydisDecodedInstruction&, const ZydisDecodedOperand*,
                               Xbyak::CodeGenerator& c) {
    c.db(0x0F);
    c.db(0x0B);
}

static const std::unordered_map<ZydisMnemonic, std::vector<PatchInfo>> Patches = {
    // Guest TSC scaling
    {ZYDIS_MNEMONIC_RDTSC, {{FilterAlways, GenerateScaledGuestRdtsc, true}}},
    {ZYDIS_MNEMONIC_RDTSCP, {{FilterAlways, GenerateScaledGuestRdtsc, true}}},

    // Guest syscalls and fatal software traps
    {ZYDIS_MNEMONIC_SYSCALL, {{FilterAlways, GenerateGuestSyscall, true}}},
    {ZYDIS_MNEMONIC_INT, {{FilterInt44, GenerateGuestInt44, false}}},

    // SSE4a
    {ZYDIS_MNEMONIC_EXTRQ, {{FilterNoSSE4a, GenerateEXTRQ, true}}},
    {ZYDIS_MNEMONIC_INSERTQ, {{FilterNoSSE4a, GenerateINSERTQ, true}}},
    {ZYDIS_MNEMONIC_MOVNTSS, {{FilterNoSSE4a, ReplaceMOVNTSS, false}}},
    {ZYDIS_MNEMONIC_MOVNTSD, {{FilterNoSSE4a, ReplaceMOVNTSD, false}}},
    {ZYDIS_MNEMONIC_RSQRTPS, {{FilterIntelCPU, GenerateRSQRTPS, true}}},
    {ZYDIS_MNEMONIC_VRSQRTPS, {{FilterIntelCPU, GenerateVRSQRTPS, true}}},
    {ZYDIS_MNEMONIC_RCPPS, {{FilterIntelCPU, GenerateRCPPS, true}}},
    {ZYDIS_MNEMONIC_VRCPPS, {{FilterIntelCPU, GenerateVRCPPS, true}}},

#if defined(__APPLE__)
    // Rosetta 2 and dynamic LDT TCB field dereference
    {ZYDIS_MNEMONIC_VCMPSS, {{FilterNegatedScalarCompare, GenerateNegatedScalarCompare, true}}},
    {ZYDIS_MNEMONIC_VMASKMOVPS, {{FilterRosetta, GenerateVMASKMOV, true}}},
    {ZYDIS_MNEMONIC_VMASKMOVPD, {{FilterRosetta, GenerateVMASKMOV, true}}},
    {ZYDIS_MNEMONIC_MOV, {{FilterAppleTcbAccess, GenerateAppleTcbAccess, true}}},
#else
    // FS segment patches
    // For most of these, Windows needs a trampoline while other platforms do not.
    {ZYDIS_MNEMONIC_XOR, {{FilterTcbAccess, GenerateTcbExclusiveOr, need_tcb_trampoline}}},
    {ZYDIS_MNEMONIC_MOV, {{FilterTcbAccess, GenerateTcbAccess, need_tcb_trampoline}}},
    {ZYDIS_MNEMONIC_CMP, {{FilterTcbAccess, GenerateTcbCompare, need_tcb_trampoline}}}
#endif
};

static std::once_flag init_flag;

struct PatchModule {
    /// Mutex controlling access to module code regions.
    std::mutex mutex{};

    /// Start of the module.
    u8* start;

    /// End of the module.
    u8* end;

    /// Tracker for patched code locations.
    std::set<u8*> patched;

    /// Addresses where RDTSC/RDTSCP/SYSCALL/INT44 was replaced with UD2.
    std::unordered_set<u8*> ud2_rdtsc;
    std::unordered_set<u8*> ud2_rdtscp;
    std::unordered_set<u8*> ud2_syscall;
    std::unordered_set<u8*> ud2_int44;

    /// Code generator for patching the module.
    Xbyak::CodeGenerator patch_gen;

    /// Code generator for writing trampoline patches.
    Xbyak::CodeGenerator trampoline_gen;

    /// Prevents repeated generation attempts after the fixed trampoline area is exhausted.
    bool trampoline_exhausted{};
    bool registered{true};

    PatchModule(u8* module_ptr, const u64 module_size, u8* trampoline_ptr,
                const u64 trampoline_size)
        : start(module_ptr), end(module_ptr + module_size), patch_gen(module_size, module_ptr),
          trampoline_gen(trampoline_size, trampoline_ptr) {}
};
static std::shared_mutex modules_mutex;
static std::map<u64, std::shared_ptr<PatchModule>> modules;

static bool HandleTrampolineError(PatchModule* module, const Xbyak::Error& error) {
    if (static_cast<int>(error) != Xbyak::ERR_CODE_IS_TOO_BIG) {
        return false;
    }
    if (!module->trampoline_exhausted) {
        LOG_WARNING(Core, "Patch trampoline space exhausted for module at {}",
                    fmt::ptr(module->start));
        module->trampoline_exhausted = true;
    }
    return true;
}

static std::shared_ptr<PatchModule> GetModule(const void* ptr) {
    std::shared_lock lock{modules_mutex};
    auto upper_bound = modules.upper_bound(reinterpret_cast<u64>(ptr));
    if (upper_bound == modules.begin()) {
        return nullptr;
    }
    return std::prev(upper_bound)->second;
}

// Windows static guest red-zone protection
static std::shared_ptr<PatchModule> GetContainingModule(const void* ptr) {
    auto module = GetModule(ptr);
    const auto* address = static_cast<const u8*>(ptr);
    return module != nullptr && address < module->end ? module : nullptr;
}

/// Returns a boolean indicating whether the instruction was patched, and the offset to advance past
/// whatever is at the current code pointer.
static std::pair<bool, u64> TryPatch(u8* code, PatchModule* module, bool allow_trampoline = true,
                                     bool runtime = false) {
    ZydisDecodedInstruction instruction;
    ZydisDecodedOperand operands[ZYDIS_MAX_OPERAND_COUNT];
    const auto status = Common::Decoder::Instance()->decodeInstruction(instruction, operands, code,
                                                                       module->end - code);
    if (!ZYAN_SUCCESS(status)) {
        return std::make_pair(false, 1);
    }

    if (Patches.contains(instruction.mnemonic)) {
        const auto& patches = Patches.at(instruction.mnemonic);
        for (const auto& patch_info : patches) {
            bool needs_trampoline = patch_info.trampoline;
            if (patch_info.filter(operands)) {
                auto& patch_gen = module->patch_gen;

                if (needs_trampoline && instruction.length < NearJumpSize) {
                    // Trampoline is needed but instruction is too short to patch.
                    // Return false and length to signal to AOT compilation that this instruction
                    // should be skipped and handled at runtime.
                    return std::make_pair(false, instruction.length);
                }

                if (needs_trampoline && (!allow_trampoline || module->trampoline_exhausted)) {
                    return std::make_pair(false, instruction.length);
                }

                struct PageProtection {
                    VAddr address;
                    MemoryPermission permissions;
                };
                std::array<PageProtection, 2> pages;
                size_t changed_pages = 0;
                MemoryManager* memory = nullptr;
                SCOPE_EXIT {
                    for (size_t i = 0; i < changed_pages; ++i) {
                        memory->GetAddressSpace().Protect(pages[i].address, GUEST_PAGE_SIZE,
                                                          pages[i].permissions);
                    }
                };
                if (runtime) {
                    memory = Memory::Instance();
                    const VAddr address = reinterpret_cast<VAddr>(code);
                    const VAddr end = address + instruction.length;
                    for (VAddr page = Common::AlignDown(address, GUEST_PAGE_SIZE); page < end;
                         page += GUEST_PAGE_SIZE) {
                        u32 protection{};
                        if (memory->QueryProtection(page, nullptr, nullptr, &protection) !=
                                KernelError::Ok ||
                            (protection & static_cast<u32>(MemoryProt::CpuExec)) == 0) {
                            return std::make_pair(false, instruction.length);
                        }
                        const auto permissions = ToHostPerm(static_cast<MemoryProt>(protection));
                        if (False(permissions & MemoryPermission::Write)) {
                            pages[changed_pages++] = {page, permissions};
                            memory->GetAddressSpace().Protect(page, GUEST_PAGE_SIZE,
                                                              MemoryPermission::ReadWriteExecute);
                        }
                    }
                }

                // Reset state and move to current code position.
                patch_gen.reset();
                patch_gen.setSize(code - patch_gen.getCode());

                if (needs_trampoline) {
                    auto& trampoline_gen = module->trampoline_gen;
                    const size_t trampoline_offset = trampoline_gen.getSize();
                    const auto trampoline_ptr = trampoline_gen.getCurr();
                    try {
                        patch_info.generator(code, instruction, operands, trampoline_gen);

                        // Return to the following instruction at the end of the trampoline.
                        trampoline_gen.jmp(code + instruction.length);
                    } catch (const Xbyak::Error& error) {
                        trampoline_gen.setSize(trampoline_offset);
                        if (HandleTrampolineError(module, error)) {
                            return std::make_pair(false, instruction.length);
                        }
                        throw;
                    }

                    // Replace instruction with near jump to the trampoline.
                    patch_gen.jmp(trampoline_ptr, Xbyak::CodeGenerator::LabelType::T_NEAR);
                } else {
                    patch_info.generator(code, instruction, operands, patch_gen);
                }

                const auto patch_size = patch_gen.getCurr() - code;
                if (patch_size > 0) {
                    ASSERT_MSG(instruction.length >= patch_size,
                               "Instruction {} with length {} is too short to replace at: {}",
                               ZydisMnemonicGetString(instruction.mnemonic), instruction.length,
                               fmt::ptr(code));

                    // Fill remaining space with nops.
                    patch_gen.nop(instruction.length - patch_size);

                    if (IsInt44Instruction(instruction, operands)) {
                        module->ud2_int44.insert(code);
                    }
                    module->patched.insert(code);
                    LOG_DEBUG(Core, "Patched instruction '{}' at: {}",
                              ZydisMnemonicGetString(instruction.mnemonic), fmt::ptr(code));
                    return std::make_pair(true, instruction.length);
                }
            }
        }
    }

    return std::make_pair(false, instruction.length);
}

static bool Is4ByteExtrqOrInsertq(void* code_address) {
    u8* bytes = (u8*)code_address;
    if (bytes[0] == 0x66 && bytes[1] == 0x0F && bytes[2] == 0x79) {
        return true; // extrq
    } else if (bytes[0] == 0xF2 && bytes[1] == 0x0F && bytes[2] == 0x79) {
        return true; // insertq
    } else {
        return false;
    }
}

static void* GetXmmPointer(void* ctx, u8 index) {
#if defined(_WIN32)
#define CASE(index)                                                                                \
    case index:                                                                                    \
        return (void*)(&((EXCEPTION_POINTERS*)ctx)->ContextRecord->Xmm##index.Low)
#elif defined(__APPLE__)
#define CASE(index)                                                                                \
    case index:                                                                                    \
        return (void*)(&((ucontext_t*)ctx)->uc_mcontext->__fs.__fpu_xmm##index);
#elif defined(__FreeBSD__)
    // In mc_fpstate
    // See <machine/npx.h> for the internals of mc_fpstate[].
#define CASE(index)                                                                                \
    case index: {                                                                                  \
        auto& mctx = ((ucontext_t*)ctx)->uc_mcontext;                                              \
        ASSERT(mctx.mc_fpformat == _MC_FPFMT_XMM);                                                 \
        auto* s_fpu = (struct savefpu*)(&mctx.mc_fpstate[0]);                                      \
        return (void*)(&(s_fpu->sv_xmm[0]));                                                       \
    }
#else
#define CASE(index)                                                                                \
    case index:                                                                                    \
        return (void*)(&((ucontext_t*)ctx)->uc_mcontext.fpregs->_xmm[index].element[0])
#endif
    switch (index) {
        CASE(0);
        CASE(1);
        CASE(2);
        CASE(3);
        CASE(4);
        CASE(5);
        CASE(6);
        CASE(7);
        CASE(8);
        CASE(9);
        CASE(10);
        CASE(11);
        CASE(12);
        CASE(13);
        CASE(14);
        CASE(15);
    default: {
        UNREACHABLE_MSG("Invalid XMM register index: {}", index);
        return nullptr;
    }
    }
#undef CASE
}

static void IncrementRip(void* ctx, u64 length) {
#if defined(_WIN32)
    ((EXCEPTION_POINTERS*)ctx)->ContextRecord->Rip += length;
#elif defined(__APPLE__)
    ((ucontext_t*)ctx)->uc_mcontext->__ss.__rip += length;
#elif defined(__FreeBSD__)
    ((ucontext_t*)ctx)->uc_mcontext.mc_rip += length;
#else
    ((ucontext_t*)ctx)->uc_mcontext.gregs[REG_RIP] += length;
#endif
}

static void SetRdtscResult(void* ctx, u64 guest_tsc, std::optional<u32> tsc_aux) {
    const u64 rax_val = static_cast<u32>(guest_tsc);
    const u64 rdx_val = static_cast<u32>(guest_tsc >> 32);
#if defined(_WIN32)
    auto* record = ((EXCEPTION_POINTERS*)ctx)->ContextRecord;
    record->Rax = rax_val;
    record->Rdx = rdx_val;
    if (tsc_aux.has_value()) {
        record->Rcx = *tsc_aux;
    }
#elif defined(__APPLE__)
    auto& ss = ((ucontext_t*)ctx)->uc_mcontext->__ss;
    ss.__rax = rax_val;
    ss.__rdx = rdx_val;
    if (tsc_aux.has_value()) {
        ss.__rcx = *tsc_aux;
    }
#elif defined(__FreeBSD__)
    auto& mctx = ((ucontext_t*)ctx)->uc_mcontext;
    mctx.mc_rax = rax_val;
    mctx.mc_rdx = rdx_val;
    if (tsc_aux.has_value()) {
        mctx.mc_rcx = *tsc_aux;
    }
#else
    auto* gregs = ((ucontext_t*)ctx)->uc_mcontext.gregs;
    gregs[REG_RAX] = static_cast<greg_t>(rax_val);
    gregs[REG_RDX] = static_cast<greg_t>(rdx_val);
    if (tsc_aux.has_value()) {
        gregs[REG_RCX] = static_cast<greg_t>(*tsc_aux);
    }
#endif
}

static bool TryExecuteScaledRdtscTrap(void* ctx, void* code_address) {
    auto module = GetContainingModule(code_address);
    if (module == nullptr) {
        return false;
    }
    auto* addr = static_cast<u8*>(code_address);
    bool is_rdtsc = false;
    bool is_rdtscp = false;
    {
        std::unique_lock lock{module->mutex};
        is_rdtsc = module->ud2_rdtsc.contains(addr);
        if (!is_rdtsc) {
            is_rdtscp = module->ud2_rdtscp.contains(addr);
        }
    }
    if (!is_rdtsc && !is_rdtscp) {
        return false;
    }

    std::optional<u32> tsc_aux;
    u64 host_tsc = 0;
    if (is_rdtscp) {
#ifdef _MSC_VER
        _mm_lfence();
        _ReadWriteBarrier();
        unsigned int aux = 0;
        host_tsc = __rdtscp(&aux);
        _mm_lfence();
        _ReadWriteBarrier();
        tsc_aux = aux;
#else
        u32 eax = 0;
        u32 edx = 0;
        u32 ecx = 0;
        asm volatile("lfence\n\t"
                     "rdtscp\n\t"
                     "lfence\n\t"
                     : "=a"(eax), "=d"(edx), "=c"(ecx));
        host_tsc = (static_cast<u64>(edx) << 32) | eax;
        tsc_aux = ecx;
#endif
    } else {
        host_tsc = Common::FencedRDTSC();
    }

    SetRdtscResult(ctx, ScaleHostTsc(host_tsc), tsc_aux);
    IncrementRip(ctx, is_rdtscp ? 3 : 2);
    return true;
}

static void ReadTrapRegs(void* ctx, SyscallRegs& regs) {
#if defined(_WIN32)
    const auto* record = ((EXCEPTION_POINTERS*)ctx)->ContextRecord;
    regs.rax = record->Rax;
    regs.rdi = record->Rdi;
    regs.rsi = record->Rsi;
    regs.rdx = record->Rdx;
    regs.r10 = record->R10;
    regs.r8 = record->R8;
    regs.r9 = record->R9;
    regs.rcx = record->Rcx;
    regs.rsp = record->Rsp;
    regs.rflags = record->EFlags;
#elif defined(__APPLE__)
    const auto& ss = ((ucontext_t*)ctx)->uc_mcontext->__ss;
    regs.rax = ss.__rax;
    regs.rdi = ss.__rdi;
    regs.rsi = ss.__rsi;
    regs.rdx = ss.__rdx;
    regs.r10 = ss.__r10;
    regs.r8 = ss.__r8;
    regs.r9 = ss.__r9;
    regs.rcx = ss.__rcx;
    regs.rsp = ss.__rsp;
    regs.rflags = ss.__rflags;
#elif defined(__FreeBSD__)
    const auto& mc = ((ucontext_t*)ctx)->uc_mcontext;
    regs.rax = mc.mc_rax;
    regs.rdi = mc.mc_rdi;
    regs.rsi = mc.mc_rsi;
    regs.rdx = mc.mc_rdx;
    regs.r10 = mc.mc_r10;
    regs.r8 = mc.mc_r8;
    regs.r9 = mc.mc_r9;
    regs.rcx = mc.mc_rcx;
    regs.rsp = mc.mc_rsp;
    regs.rflags = mc.mc_rflags;
#else
    const auto* gregs = ((ucontext_t*)ctx)->uc_mcontext.gregs;
    regs.rax = static_cast<u64>(gregs[REG_RAX]);
    regs.rdi = static_cast<u64>(gregs[REG_RDI]);
    regs.rsi = static_cast<u64>(gregs[REG_RSI]);
    regs.rdx = static_cast<u64>(gregs[REG_RDX]);
    regs.r10 = static_cast<u64>(gregs[REG_R10]);
    regs.r8 = static_cast<u64>(gregs[REG_R8]);
    regs.r9 = static_cast<u64>(gregs[REG_R9]);
    regs.rcx = static_cast<u64>(gregs[REG_RCX]);
    regs.rsp = static_cast<u64>(gregs[REG_RSP]);
    regs.rflags = static_cast<u64>(gregs[REG_EFL]);
#endif
}

static void WriteTrapResult(void* ctx, const SyscallRegs& regs) {
#if defined(_WIN32)
    auto* record = ((EXCEPTION_POINTERS*)ctx)->ContextRecord;
    record->Rax = regs.rax;
    record->Rdx = regs.rdx;
    record->EFlags = static_cast<DWORD>((record->EFlags & ~1UL) | (regs.rflags & 1ULL));
#elif defined(__APPLE__)
    auto& ss = ((ucontext_t*)ctx)->uc_mcontext->__ss;
    ss.__rax = regs.rax;
    ss.__rdx = regs.rdx;
    ss.__rflags = (ss.__rflags & ~1ULL) | (regs.rflags & 1ULL);
#elif defined(__FreeBSD__)
    auto& mc = ((ucontext_t*)ctx)->uc_mcontext;
    mc.mc_rax = regs.rax;
    mc.mc_rdx = regs.rdx;
    mc.mc_rflags = (mc.mc_rflags & ~1LL) | (regs.rflags & 1ULL);
#else
    auto* gregs = ((ucontext_t*)ctx)->uc_mcontext.gregs;
    gregs[REG_RAX] = static_cast<greg_t>(regs.rax);
    gregs[REG_RDX] = static_cast<greg_t>(regs.rdx);
    gregs[REG_EFL] =
        static_cast<greg_t>((static_cast<u64>(gregs[REG_EFL]) & ~1ULL) | (regs.rflags & 1ULL));
#endif
}

static void PS4_SYSV_ABI ChildFatalAbortOnHost(void*) {
    Libraries::Kernel::exit(-1);
}

static void GuestChildFatalAbortTrampoline() {
    RunOnHostSyscallStack(nullptr, &ChildFatalAbortOnHost);
    Libraries::Kernel::exit(-1);
}

bool RedirectChildFatalAbort(void* ctx) {
    auto* proc = Core::TryCurProc();
    if (ctx == nullptr || proc == nullptr || proc->pid == Core::PrimaryProc().pid) {
        return false;
    }
    SyscallRegs regs{};
    ReadTrapRegs(ctx, regs);
    const u64 trampoline_rsp = (regs.rsp & ~15ULL) - 128 - 8;
    const u64 trampoline_rip = reinterpret_cast<u64>(&GuestChildFatalAbortTrampoline);
#if defined(_WIN32)
    auto* record = ((EXCEPTION_POINTERS*)ctx)->ContextRecord;
    record->Rsp = trampoline_rsp;
    record->Rip = trampoline_rip;
#elif defined(__APPLE__)
    auto& ss = ((ucontext_t*)ctx)->uc_mcontext->__ss;
    ss.__rsp = trampoline_rsp;
    ss.__rip = trampoline_rip;
#elif defined(__FreeBSD__)
    auto& mc = ((ucontext_t*)ctx)->uc_mcontext;
    mc.mc_rsp = trampoline_rsp;
    mc.mc_rip = trampoline_rip;
#else
    auto* gregs = ((ucontext_t*)ctx)->uc_mcontext.gregs;
    gregs[REG_RSP] = static_cast<greg_t>(trampoline_rsp);
    gregs[REG_RIP] = static_cast<greg_t>(trampoline_rip);
#endif
    return true;
}

static bool TryExecuteSyscallOrInt44Trap(void* ctx, void* code_address) {
    auto module = GetContainingModule(code_address);
    if (module == nullptr) {
        return false;
    }
    auto* addr = static_cast<u8*>(code_address);
    bool is_syscall = false;
    bool is_int44 = false;
    {
        std::unique_lock lock{module->mutex};
        is_syscall = module->ud2_syscall.contains(addr);
        if (!is_syscall) {
            is_int44 = module->ud2_int44.contains(addr);
        }
    }
    if (is_int44) {
        SyscallRegs regs{};
        ReadTrapRegs(ctx, regs);
        const u64 caller_rip = regs.rsp != 0 ? *reinterpret_cast<const u64*>(regs.rsp) : 0;
        if (auto* proc = Core::TryCurProc();
            proc != nullptr && proc->pid != Core::PrimaryProc().pid) {
            LOG_CRITICAL(Core,
                         "Child process {} (pid={}) fatal int 0x44 trap at {} (module base {}, "
                         "offset {:#x}, caller {:#x}, rax={:#x} rdi={:#x} rsi={:#x})",
                         proc->process_name, proc->pid, fmt::ptr(code_address),
                         fmt::ptr(module->start), addr - module->start, caller_rip, regs.rax,
                         regs.rdi, regs.rsi);
            return RedirectChildFatalAbort(ctx);
        }
        UNREACHABLE_MSG(
            "Guest fatal int 0x44 trap at {} (module base {}, offset {:#x}, caller {:#x}, "
            "rax={:#x} rdi={:#x} rsi={:#x})",
            fmt::ptr(code_address), fmt::ptr(module->start), addr - module->start, caller_rip,
            regs.rax, regs.rdi, regs.rsi);
    }
    if (!is_syscall) {
        return false;
    }

    auto* host_ctx = Libraries::Kernel::g_curhostthread;
    void* const prev_trap_ctx =
        host_ctx != nullptr
            ? host_ctx->active_trap_host_ucontext.exchange(ctx, std::memory_order_release)
            : nullptr;
    SCOPE_EXIT {
        if (host_ctx != nullptr) {
            host_ctx->active_trap_host_ucontext.store(prev_trap_ctx, std::memory_order_release);
        }
    };

    SyscallRegs regs{};
    regs.rip = reinterpret_cast<u64>(code_address) + 2;
    ReadTrapRegs(ctx, regs);
    DispatchGuestSyscall(&regs);
    WriteTrapResult(ctx, regs);
    IncrementRip(ctx, 2);
    return true;
}

static bool TryExecuteIllegalInstruction(void* ctx, void* code_address) {
    // We need to decode the instruction to find out what it is. Normally we'd use a fully fleshed
    // out decoder like Zydis, however Zydis does a bunch of stuff that impact performance that we
    // don't care about. We can get information about the instruction a lot faster by writing a mini
    // decoder here, since we know it is definitely an extrq or an insertq. If for some reason we
    // need to interpret more instructions in the future (I don't see why we would), we can revert
    // to using Zydis.
    ZydisMnemonic mnemonic;
    u8* bytes = (u8*)code_address;
    if (bytes[0] == 0x66) {
        mnemonic = ZYDIS_MNEMONIC_EXTRQ;
    } else if (bytes[0] == 0xF2) {
        mnemonic = ZYDIS_MNEMONIC_INSERTQ;
    } else {
        ZydisDecodedInstruction instruction;
        ZydisDecodedOperand operands[ZYDIS_MAX_OPERAND_COUNT];
        const auto status =
            Common::Decoder::Instance()->decodeInstruction(instruction, operands, code_address);
        LOG_ERROR(Core, "Unhandled illegal instruction at code address {}: {}",
                  fmt::ptr(code_address),
                  ZYAN_SUCCESS(status) ? ZydisMnemonicGetString(instruction.mnemonic)
                                       : "Failed to decode");
        return false;
    }

    ASSERT(bytes[1] == 0x0F && bytes[2] == 0x79);

    // Note: It's guaranteed that there's no REX prefix in these instructions checked by
    // Is4ByteExtrqOrInsertq
    u8 modrm = bytes[3];
    u8 rm = modrm & 0b111;
    u8 reg = (modrm >> 3) & 0b111;
    u8 mod = (modrm >> 6) & 0b11;

    ASSERT(mod == 0b11); // Any instruction we interpret here uses reg/reg addressing only

    int dstIndex = reg;
    int srcIndex = rm;

    switch (mnemonic) {
    case ZYDIS_MNEMONIC_EXTRQ: {
        const auto dst = GetXmmPointer(ctx, dstIndex);
        const auto src = GetXmmPointer(ctx, srcIndex);

        u64 lowQWordSrc;
        memcpy(&lowQWordSrc, src, sizeof(lowQWordSrc));

        u64 lowQWordDst;
        memcpy(&lowQWordDst, dst, sizeof(lowQWordDst));

        u64 length = lowQWordSrc & 0x3F;
        u64 mask;
        if (length == 0) {
            length = 64; // for the check below
            mask = 0xFFFF'FFFF'FFFF'FFFF;
        } else {
            mask = (1ULL << length) - 1;
        }

        u64 index = (lowQWordSrc >> 8) & 0x3F;
        if (length + index > 64) {
            // Undefined behavior if length + index is bigger than 64 according to the spec,
            // we'll warn and continue execution.
            LOG_TRACE(Core,
                      "extrq at {} with length {} and index {} is bigger than 64, "
                      "undefined behavior",
                      fmt::ptr(code_address), length, index);
        }

        lowQWordDst >>= index;
        lowQWordDst &= mask;

        memset((u8*)dst + sizeof(u64), 0, sizeof(u64));
        memcpy(dst, &lowQWordDst, sizeof(lowQWordDst));

        IncrementRip(ctx, 4);

        return true;
    }
    case ZYDIS_MNEMONIC_INSERTQ: {
        const auto dst = GetXmmPointer(ctx, dstIndex);
        const auto src = GetXmmPointer(ctx, srcIndex);

        u64 lowQWordSrc, highQWordSrc;
        memcpy(&lowQWordSrc, src, sizeof(lowQWordSrc));
        memcpy(&highQWordSrc, (u8*)src + 8, sizeof(highQWordSrc));

        u64 lowQWordDst;
        memcpy(&lowQWordDst, dst, sizeof(lowQWordDst));

        u64 length = highQWordSrc & 0x3F;
        u64 mask;
        if (length == 0) {
            length = 64; // for the check below
            mask = 0xFFFF'FFFF'FFFF'FFFF;
        } else {
            mask = (1ULL << length) - 1;
        }

        u64 index = (highQWordSrc >> 8) & 0x3F;
        if (length + index > 64) {
            // Undefined behavior if length + index is bigger than 64 according to the spec,
            // we'll warn and continue execution.
            LOG_TRACE(Core,
                      "insertq at {} with length {} and index {} is bigger than 64, "
                      "undefined behavior",
                      fmt::ptr(code_address), length, index);
        }

        lowQWordSrc &= mask;
        lowQWordDst &= ~(mask << index);
        lowQWordDst |= lowQWordSrc << index;

        memset((u8*)dst + sizeof(u64), 0, sizeof(u64));
        memcpy(dst, &lowQWordDst, sizeof(lowQWordDst));

        IncrementRip(ctx, 4);

        return true;
    }
    default: {
        UNREACHABLE();
    }
    }

    UNREACHABLE();
}

static bool TryPatchJit(void* code_address) {
    auto* code = static_cast<u8*>(code_address);
    auto module = GetContainingModule(code);
    if (module == nullptr) {
        return false;
    }

    std::unique_lock lock{module->mutex};

    if (!module->registered) {
        return false;
    }

    // Return early if already patched, in case multiple threads signaled at the same time.
    if (module->patched.contains(code)) {
        return true;
    }

    return TryPatch(code, module.get(), true, true).first;
}

static void TryPatchAot(void* code_address, u64 code_size) {
    auto* code = static_cast<u8*>(code_address);
    auto module = GetContainingModule(code);
    if (module == nullptr) {
        return;
    }

    std::unique_lock lock{module->mutex};

    const auto* end = code + code_size;
    while (code < end) {
        code += TryPatch(code, module.get(), false).second;
    }
}

// ============================================================================
// Windows static guest red-zone protection
// ============================================================================

namespace WindowsGuestRedZoneProtection {
namespace {

std::atomic active_mode{WindowsGuestRedZoneProtectionMode::Disabled};

} // namespace

void SetActiveMode(WindowsGuestRedZoneProtectionMode mode) noexcept {
    active_mode.store(mode, std::memory_order_release);
}

WindowsGuestRedZoneProtectionMode GetActiveMode() noexcept {
    return active_mode.load(std::memory_order_acquire);
}

bool IsStaticPatchingEnabled() noexcept {
    return GetActiveMode() == WindowsGuestRedZoneProtectionMode::StaticPatching;
}

} // namespace WindowsGuestRedZoneProtection

namespace {

constexpr size_t GuestRedZoneSize = 128;
constexpr size_t ShortJumpSize = 2;
using RedZoneMask = std::bitset<GuestRedZoneSize>;

struct DecodedCodeInstruction {
    uintptr_t address{};
    ZydisDecodedInstruction instruction{};
    std::array<ZydisDecodedOperand, ZYDIS_MAX_OPERAND_COUNT> operands{};
    RedZoneMask red_zone_use{};
    RedZoneMask red_zone_def{};
    RedZoneMask red_zone_live{};
    bool accesses_memory{};
    bool uses_stack_pointer{};
    bool has_red_zone_operand{};
    bool has_unmodeled_red_zone_operand{};
    bool changes_stack_pointer{};
    bool replaces_stack_pointer{};
    std::optional<s64> stack_pointer_delta;
};

struct DecodedFunction {
    std::map<uintptr_t, DecodedCodeInstruction> instructions;
    std::set<uintptr_t> branch_targets;
    bool uses_red_zone{};
    bool has_indirect_branch{};
    bool requires_conservative_red_zone_tracking{};
};

struct InstructionRewrite {
    const PatchInfo* cpu_patch{};
    bool protect_red_zone{};
    bool protected_indirect_call{};
};

bool IsStackPointerRegister(ZydisRegister reg) {
    return reg != ZYDIS_REGISTER_NONE &&
           ZydisRegisterGetLargestEnclosing(ZYDIS_MACHINE_MODE_LONG_64, reg) == ZYDIS_REGISTER_RSP;
}

bool IsControlFlowTerminator(const ZydisDecodedInstruction& instruction) {
    return instruction.meta.category == ZYDIS_CATEGORY_UNCOND_BR ||
           instruction.meta.category == ZYDIS_CATEGORY_RET ||
           instruction.meta.category == ZYDIS_CATEGORY_INTERRUPT ||
           instruction.meta.category == ZYDIS_CATEGORY_SYSRET ||
           instruction.mnemonic == ZYDIS_MNEMONIC_UD2;
}

uintptr_t GetRelativeTarget(const DecodedCodeInstruction& decoded) {
    for (u8 index = 0; index < decoded.instruction.operand_count_visible; ++index) {
        const auto& operand = decoded.operands[index];
        if (operand.type != ZYDIS_OPERAND_TYPE_IMMEDIATE || !operand.imm.is_relative) {
            continue;
        }

        ZyanU64 target{};
        if (ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&decoded.instruction, &operand, decoded.address,
                                                  &target))) {
            return target;
        }
    }
    return 0;
}

DecodedCodeInstruction DecodeCodeInstruction(uintptr_t address, uintptr_t end) {
    DecodedCodeInstruction decoded{.address = address};
    const auto status = Common::Decoder::Instance()->decodeInstruction(
        decoded.instruction, decoded.operands.data(), reinterpret_cast<void*>(address),
        end - address);
    if (!ZYAN_SUCCESS(status)) {
        decoded.instruction.length = 0;
        return decoded;
    }

    for (u8 index = 0; index < decoded.instruction.operand_count; ++index) {
        const auto& operand = decoded.operands[index];
        if (operand.type == ZYDIS_OPERAND_TYPE_REGISTER) {
            decoded.uses_stack_pointer |= IsStackPointerRegister(operand.reg.value);
            if (IsStackPointerRegister(operand.reg.value) &&
                (operand.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) != 0 &&
                decoded.instruction.meta.category != ZYDIS_CATEGORY_CALL &&
                decoded.instruction.meta.category != ZYDIS_CATEGORY_RET) {
                decoded.changes_stack_pointer = true;
            }
            continue;
        }
        if (operand.type != ZYDIS_OPERAND_TYPE_MEMORY) {
            continue;
        }

        const bool stack_relative =
            IsStackPointerRegister(operand.mem.base) || IsStackPointerRegister(operand.mem.index);
        decoded.uses_stack_pointer |= stack_relative;
        constexpr ZydisOperandActions MemoryAccessMask =
            ZYDIS_OPERAND_ACTION_MASK_READ | ZYDIS_OPERAND_ACTION_MASK_WRITE;
        if (decoded.instruction.mnemonic != ZYDIS_MNEMONIC_LEA &&
            decoded.instruction.mnemonic != ZYDIS_MNEMONIC_NOP && !stack_relative &&
            (operand.actions & MemoryAccessMask) != 0) {
            decoded.accesses_memory = true;
        }
    }

    if (decoded.changes_stack_pointer) {
        const auto& operands = decoded.operands;
        if (decoded.instruction.mnemonic == ZYDIS_MNEMONIC_MOV &&
            operands[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
            IsStackPointerRegister(operands[0].reg.value) &&
            operands[1].type == ZYDIS_OPERAND_TYPE_MEMORY) {
            decoded.replaces_stack_pointer = true;
        } else if ((decoded.instruction.mnemonic == ZYDIS_MNEMONIC_ADD ||
                    decoded.instruction.mnemonic == ZYDIS_MNEMONIC_SUB) &&
                   operands[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
                   IsStackPointerRegister(operands[0].reg.value) &&
                   operands[1].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
            const s64 immediate = operands[1].imm.is_signed
                                      ? operands[1].imm.value.s
                                      : static_cast<s64>(operands[1].imm.value.u);
            decoded.stack_pointer_delta =
                decoded.instruction.mnemonic == ZYDIS_MNEMONIC_ADD ? immediate : -immediate;
        } else if (decoded.instruction.mnemonic == ZYDIS_MNEMONIC_LEA &&
                   operands[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
                   IsStackPointerRegister(operands[0].reg.value) &&
                   operands[1].type == ZYDIS_OPERAND_TYPE_MEMORY &&
                   IsStackPointerRegister(operands[1].mem.base) &&
                   operands[1].mem.index == ZYDIS_REGISTER_NONE) {
            decoded.stack_pointer_delta = operands[1].mem.disp.value;
        } else if (decoded.instruction.mnemonic == ZYDIS_MNEMONIC_PUSH ||
                   decoded.instruction.mnemonic == ZYDIS_MNEMONIC_PUSHF ||
                   decoded.instruction.mnemonic == ZYDIS_MNEMONIC_PUSHFD ||
                   decoded.instruction.mnemonic == ZYDIS_MNEMONIC_PUSHFQ) {
            decoded.stack_pointer_delta = -static_cast<s64>(sizeof(u64));
        } else if (decoded.instruction.mnemonic == ZYDIS_MNEMONIC_POP ||
                   decoded.instruction.mnemonic == ZYDIS_MNEMONIC_POPF ||
                   decoded.instruction.mnemonic == ZYDIS_MNEMONIC_POPFD ||
                   decoded.instruction.mnemonic == ZYDIS_MNEMONIC_POPFQ) {
            decoded.stack_pointer_delta = sizeof(u64);
        }
    }

    for (u8 index = 0; index < decoded.instruction.operand_count_visible; ++index) {
        const auto& operand = decoded.operands[index];
        if (operand.type != ZYDIS_OPERAND_TYPE_MEMORY ||
            !IsStackPointerRegister(operand.mem.base) || operand.mem.disp.size == 0 ||
            operand.mem.disp.value >= 0) {
            continue;
        }

        decoded.has_red_zone_operand = true;
        if (decoded.instruction.mnemonic == ZYDIS_MNEMONIC_LEA) {
            if (decoded.stack_pointer_delta.has_value()) {
                decoded.has_red_zone_operand = false;
                continue;
            }
            decoded.has_unmodeled_red_zone_operand = true;
            continue;
        }

        const s64 access_start = operand.mem.disp.value;
        const s64 access_size = std::max<s64>(operand.size / 8, 1);
        const s64 range_start = std::max(access_start, -static_cast<s64>(GuestRedZoneSize));
        const s64 range_end = std::min(access_start + access_size, static_cast<s64>(0));
        for (s64 offset = range_start; offset < range_end; ++offset) {
            const size_t bit = static_cast<size_t>(offset + static_cast<s64>(GuestRedZoneSize));
            if ((operand.actions & ZYDIS_OPERAND_ACTION_MASK_READ) != 0) {
                decoded.red_zone_use.set(bit);
            }
            if ((operand.actions & ZYDIS_OPERAND_ACTION_WRITE) != 0) {
                decoded.red_zone_def.set(bit);
            }
        }
    }
    return decoded;
}

bool IsSameRegister(ZydisRegister lhs, ZydisRegister rhs) {
    return lhs != ZYDIS_REGISTER_NONE && rhs != ZYDIS_REGISTER_NONE &&
           ZydisRegisterGetLargestEnclosing(ZYDIS_MACHINE_MODE_LONG_64, lhs) ==
               ZydisRegisterGetLargestEnclosing(ZYDIS_MACHINE_MODE_LONG_64, rhs);
}

bool WritesRegister(const DecodedCodeInstruction& decoded, ZydisRegister reg) {
    return std::ranges::any_of(std::span{decoded.operands}.first(decoded.instruction.operand_count),
                               [reg](const ZydisDecodedOperand& operand) {
                                   return operand.type == ZYDIS_OPERAND_TYPE_REGISTER &&
                                          (operand.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) !=
                                              0 &&
                                          IsSameRegister(operand.reg.value, reg);
                               });
}

std::optional<uintptr_t> ResolveLeaIndirectJump(const DecodedFunction& function,
                                                uintptr_t branch_address, uintptr_t segment_start,
                                                uintptr_t segment_end) {
    const auto branch = function.instructions.find(branch_address);
    if (branch == function.instructions.end() ||
        branch->second.instruction.mnemonic != ZYDIS_MNEMONIC_JMP ||
        branch->second.operands[0].type != ZYDIS_OPERAND_TYPE_REGISTER) {
        return std::nullopt;
    }
    const ZydisRegister target_reg = branch->second.operands[0].reg.value;

    constexpr size_t MaxInterveningInstructions = 4;
    auto cursor = branch;
    for (size_t count = 0; count <= MaxInterveningInstructions; ++count) {
        if (cursor == function.instructions.begin()) {
            return std::nullopt;
        }
        const auto prev = std::prev(cursor);
        if (prev->first + prev->second.instruction.length != cursor->first ||
            IsControlFlowTerminator(prev->second.instruction)) {
            return std::nullopt;
        }
        cursor = prev;
        const auto& decoded = cursor->second;
        if (!WritesRegister(decoded, target_reg)) {
            continue;
        }
        if (decoded.instruction.mnemonic != ZYDIS_MNEMONIC_LEA ||
            decoded.operands[0].type != ZYDIS_OPERAND_TYPE_REGISTER ||
            !IsSameRegister(decoded.operands[0].reg.value, target_reg) ||
            decoded.operands[1].type != ZYDIS_OPERAND_TYPE_MEMORY ||
            decoded.operands[1].mem.base != ZYDIS_REGISTER_RIP ||
            decoded.operands[1].mem.index != ZYDIS_REGISTER_NONE) {
            return std::nullopt;
        }
        ZyanU64 target{};
        if (!ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&decoded.instruction, &decoded.operands[1],
                                                   decoded.address, &target)) ||
            target < segment_start || target >= segment_end) {
            return std::nullopt;
        }
        if (std::ranges::any_of(function.branch_targets, [&](uintptr_t bt) {
                return bt > decoded.address && bt <= branch_address;
            })) {
            return std::nullopt;
        }
        return static_cast<uintptr_t>(target);
    }
    return std::nullopt;
}

std::optional<std::vector<uintptr_t>> ResolveBoundedJumpTable(
    const DecodedFunction& function, uintptr_t branch_address, uintptr_t function_start,
    uintptr_t function_end, uintptr_t segment_start, uintptr_t segment_end) {
    const auto branch = function.instructions.find(branch_address);
    if (branch == function.instructions.end() ||
        branch->second.instruction.mnemonic != ZYDIS_MNEMONIC_JMP ||
        branch->second.operands[0].type != ZYDIS_OPERAND_TYPE_REGISTER) {
        return std::nullopt;
    }
    const ZydisRegister target_reg = branch->second.operands[0].reg.value;

    const auto previous_contiguous = [&function](auto instruction) {
        if (instruction == function.instructions.begin()) {
            return function.instructions.end();
        }
        const auto previous = std::prev(instruction);
        return previous->first + previous->second.instruction.length == instruction->first
                   ? previous
                   : function.instructions.end();
    };

    constexpr size_t MaxInterveningInstructions = 4;
    auto add = function.instructions.end();
    auto pattern_cursor = branch;
    for (size_t count = 0; count <= MaxInterveningInstructions; ++count) {
        const auto candidate = previous_contiguous(pattern_cursor);
        if (candidate == function.instructions.end()) {
            break;
        }
        const auto& decoded = candidate->second;
        if (decoded.instruction.mnemonic == ZYDIS_MNEMONIC_ADD &&
            decoded.operands[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
            IsSameRegister(decoded.operands[0].reg.value, target_reg) &&
            decoded.operands[1].type == ZYDIS_OPERAND_TYPE_REGISTER) {
            add = candidate;
            break;
        }
        if (WritesRegister(decoded, target_reg) || IsControlFlowTerminator(decoded.instruction)) {
            return std::nullopt;
        }
        pattern_cursor = candidate;
    }
    if (add == function.instructions.end()) {
        return std::nullopt;
    }
    const ZydisRegister table_reg = add->second.operands[1].reg.value;

    const auto load = previous_contiguous(add);
    if (load == function.instructions.end() ||
        load->second.instruction.mnemonic != ZYDIS_MNEMONIC_MOVSXD ||
        load->second.operands[0].type != ZYDIS_OPERAND_TYPE_REGISTER ||
        !IsSameRegister(load->second.operands[0].reg.value, target_reg) ||
        load->second.operands[1].type != ZYDIS_OPERAND_TYPE_MEMORY ||
        !IsSameRegister(load->second.operands[1].mem.base, table_reg) ||
        load->second.operands[1].mem.index == ZYDIS_REGISTER_NONE ||
        load->second.operands[1].mem.scale != sizeof(s32)) {
        return std::nullopt;
    }
    const ZydisRegister index_reg = load->second.operands[1].mem.index;

    constexpr size_t MaxPatternInstructions = 64;
    std::optional<size_t> table_size;
    std::optional<uintptr_t> guarded_path_start;
    auto cursor = load;
    for (size_t count = 0; count < MaxPatternInstructions; ++count) {
        cursor = previous_contiguous(cursor);
        if (cursor == function.instructions.end()) {
            break;
        }
        const auto& decoded = cursor->second;
        if (decoded.instruction.mnemonic == ZYDIS_MNEMONIC_CMP &&
            decoded.operands[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
            IsSameRegister(decoded.operands[0].reg.value, index_reg) &&
            decoded.operands[1].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
            const uintptr_t next_address = decoded.address + decoded.instruction.length;
            const auto bounds_branch = function.instructions.find(next_address);
            if (bounds_branch == function.instructions.end()) {
                return std::nullopt;
            }
            const s64 bound = decoded.operands[1].imm.is_signed
                                  ? decoded.operands[1].imm.value.s
                                  : static_cast<s64>(decoded.operands[1].imm.value.u);
            if (bound < 0) {
                return std::nullopt;
            }
            if (bounds_branch->second.instruction.mnemonic == ZYDIS_MNEMONIC_JNBE) {
                table_size = static_cast<size_t>(bound) + 1;
            } else if (bounds_branch->second.instruction.mnemonic == ZYDIS_MNEMONIC_JNB) {
                table_size = static_cast<size_t>(bound);
            } else {
                return std::nullopt;
            }
            guarded_path_start = next_address + bounds_branch->second.instruction.length;
            break;
        }
        if (WritesRegister(decoded, index_reg)) {
            return std::nullopt;
        }
    }
    if (!table_size) {
        return std::nullopt;
    }
    if (std::ranges::any_of(function.branch_targets, [&](uintptr_t target) {
            return target >= *guarded_path_start && target <= branch_address;
        })) {
        return std::nullopt;
    }

    const auto decode_table_address =
        [table_reg](const DecodedCodeInstruction& decoded) -> std::optional<uintptr_t> {
        if (decoded.instruction.mnemonic != ZYDIS_MNEMONIC_LEA ||
            decoded.operands[0].type != ZYDIS_OPERAND_TYPE_REGISTER ||
            !IsSameRegister(decoded.operands[0].reg.value, table_reg) ||
            decoded.operands[1].type != ZYDIS_OPERAND_TYPE_MEMORY) {
            return std::nullopt;
        }
        ZyanU64 absolute_address{};
        if (!ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&decoded.instruction, &decoded.operands[1],
                                                   decoded.address, &absolute_address))) {
            return std::nullopt;
        }
        return absolute_address;
    };

    std::set<uintptr_t> table_candidates;
    cursor = load;
    for (size_t count = 0; count < MaxPatternInstructions; ++count) {
        cursor = previous_contiguous(cursor);
        if (cursor == function.instructions.end()) {
            break;
        }
        if (!WritesRegister(cursor->second, table_reg)) {
            continue;
        }
        if (const auto address = decode_table_address(cursor->second)) {
            table_candidates.insert(*address);
        }
        break;
    }
    if (table_candidates.empty()) {
        for (const auto& [address, decoded] : function.instructions) {
            if (address >= branch_address) {
                break;
            }
            if (const auto table_address = decode_table_address(decoded)) {
                table_candidates.insert(*table_address);
            }
        }
    }
    constexpr size_t MaxJumpTableEntries = 4096;
    if (*table_size == 0 || *table_size > MaxJumpTableEntries) {
        return std::nullopt;
    }

    std::optional<std::vector<uintptr_t>> resolved_targets;
    for (const uintptr_t table_address : table_candidates) {
        if (table_address < segment_start || table_address > segment_end ||
            *table_size > (segment_end - table_address) / sizeof(s32)) {
            continue;
        }

        std::vector<uintptr_t> targets;
        targets.reserve(*table_size);
        bool valid = true;
        for (size_t index = 0; index < *table_size; ++index) {
            s32 offset;
            std::memcpy(&offset,
                        reinterpret_cast<const void*>(table_address + index * sizeof(offset)),
                        sizeof(offset));
            const s64 target = static_cast<s64>(table_address) + offset;
            if (target < static_cast<s64>(function_start) ||
                target >= static_cast<s64>(function_end)) {
                valid = false;
                break;
            }
            targets.push_back(static_cast<uintptr_t>(target));
        }
        if (!valid) {
            continue;
        }
        std::ranges::sort(targets);
        targets.erase(std::ranges::unique(targets).begin(), targets.end());
        if (resolved_targets) {
            return std::nullopt;
        }
        resolved_targets = std::move(targets);
    }
    return resolved_targets;
}

DecodedFunction DecodeFunction(uintptr_t function_start, uintptr_t function_end,
                               uintptr_t segment_start, uintptr_t segment_end) {
    DecodedFunction function;
    std::vector<uintptr_t> blocks{function_start};
    std::unordered_set<uintptr_t> visited;
    std::set<uintptr_t> indirect_branches;
    std::set<uintptr_t> resolved_indirect_branches;

    while (true) {
        while (!blocks.empty()) {
            uintptr_t address = blocks.back();
            blocks.pop_back();

            while (address >= function_start && address < function_end &&
                   !visited.contains(address)) {
                visited.insert(address);
                auto decoded = DecodeCodeInstruction(address, function_end);
                if (decoded.instruction.length == 0) {
                    break;
                }

                function.uses_red_zone |= decoded.has_red_zone_operand;
                function.requires_conservative_red_zone_tracking |=
                    decoded.has_unmodeled_red_zone_operand ||
                    (decoded.changes_stack_pointer && !decoded.stack_pointer_delta.has_value());

                const uintptr_t next_address = address + decoded.instruction.length;
                const uintptr_t branch_target = GetRelativeTarget(decoded);
                if (branch_target >= function_start && branch_target < function_end) {
                    function.branch_targets.insert(branch_target);
                }
                function.instructions.emplace(address, decoded);

                if (decoded.instruction.meta.category == ZYDIS_CATEGORY_COND_BR) {
                    if (branch_target >= function_start && branch_target < function_end) {
                        blocks.push_back(branch_target);
                    }
                } else if (IsControlFlowTerminator(decoded.instruction)) {
                    if (decoded.instruction.meta.category == ZYDIS_CATEGORY_UNCOND_BR &&
                        branch_target >= function_start && branch_target < function_end) {
                        blocks.push_back(branch_target);
                    } else if (decoded.instruction.meta.category == ZYDIS_CATEGORY_UNCOND_BR &&
                               branch_target == 0) {
                        indirect_branches.insert(address);
                    }
                    break;
                }
                address = next_address;
            }
        }

        bool discovered_block = false;
        for (const uintptr_t branch_address : indirect_branches) {
            if (resolved_indirect_branches.contains(branch_address)) {
                continue;
            }
            if (const auto lea_target =
                    ResolveLeaIndirectJump(function, branch_address, segment_start, segment_end)) {
                resolved_indirect_branches.insert(branch_address);
                if (*lea_target >= function_start && *lea_target < function_end) {
                    function.branch_targets.insert(*lea_target);
                    if (!visited.contains(*lea_target)) {
                        blocks.push_back(*lea_target);
                        discovered_block = true;
                    }
                }
                continue;
            }
            const auto targets = ResolveBoundedJumpTable(function, branch_address, function_start,
                                                         function_end, segment_start, segment_end);
            if (!targets) {
                continue;
            }
            resolved_indirect_branches.insert(branch_address);
            for (const uintptr_t target : *targets) {
                function.branch_targets.insert(target);
                if (!visited.contains(target)) {
                    blocks.push_back(target);
                    discovered_block = true;
                }
            }
        }
        if (!discovered_block) {
            break;
        }
    }
    function.has_indirect_branch = indirect_branches.size() != resolved_indirect_branches.size();
    return function;
}

RedZoneMask TranslateRedZoneMask(const RedZoneMask& mask, s64 stack_pointer_delta) {
    RedZoneMask translated;
    for (size_t bit = 0; bit < GuestRedZoneSize; ++bit) {
        if (!mask.test(bit)) {
            continue;
        }
        const s64 after_offset = static_cast<s64>(bit) - static_cast<s64>(GuestRedZoneSize);
        const s64 before_offset = after_offset + stack_pointer_delta;
        if (before_offset >= -static_cast<s64>(GuestRedZoneSize) && before_offset < 0) {
            translated.set(static_cast<size_t>(before_offset + static_cast<s64>(GuestRedZoneSize)));
        }
    }
    return translated;
}

void AnalyzeRedZoneLiveness(DecodedFunction& function) {
    if (!function.uses_red_zone) {
        return;
    }

    if (function.has_indirect_branch || function.requires_conservative_red_zone_tracking ||
        std::ranges::any_of(function.branch_targets, [&function](uintptr_t target) {
            return !function.instructions.contains(target);
        })) {
        for (auto& [_, decoded] : function.instructions) {
            decoded.red_zone_live.set();
        }
        return;
    }

    std::vector<DecodedCodeInstruction*> instructions;
    instructions.reserve(function.instructions.size());
    std::map<uintptr_t, size_t> indices;
    for (auto& [address, decoded] : function.instructions) {
        indices.emplace(address, instructions.size());
        instructions.push_back(&decoded);
    }

    std::vector<RedZoneMask> live_in(instructions.size());
    bool changed;
    do {
        changed = false;
        for (size_t reverse_index = instructions.size(); reverse_index-- > 0;) {
            const auto& decoded = *instructions[reverse_index];
            RedZoneMask live_out;

            const auto add_successor = [&](uintptr_t address) {
                if (const auto successor = indices.find(address); successor != indices.end()) {
                    live_out |= live_in[successor->second];
                }
            };

            const uintptr_t next_address = decoded.address + decoded.instruction.length;
            const uintptr_t branch_target = GetRelativeTarget(decoded);
            if (decoded.instruction.meta.category == ZYDIS_CATEGORY_COND_BR) {
                add_successor(next_address);
                add_successor(branch_target);
            } else if (decoded.instruction.meta.category == ZYDIS_CATEGORY_UNCOND_BR) {
                add_successor(branch_target);
            } else if (!IsControlFlowTerminator(decoded.instruction)) {
                add_successor(next_address);
            }

            const RedZoneMask translated_live_out =
                decoded.stack_pointer_delta.has_value()
                    ? TranslateRedZoneMask(live_out, *decoded.stack_pointer_delta)
                    : live_out;
            const RedZoneMask new_live_in =
                decoded.red_zone_use | (translated_live_out & ~decoded.red_zone_def);
            if (new_live_in != live_in[reverse_index]) {
                live_in[reverse_index] = new_live_in;
                changed = true;
            }
        }
    } while (changed);

    for (size_t index = 0; index < instructions.size(); ++index) {
        instructions[index]->red_zone_live = live_in[index];
    }
}

bool EncodeRelocatedInstruction(const DecodedCodeInstruction& decoded,
                                Xbyak::CodeGenerator& generator) {
    ZydisEncoderRequest request;
    if (!ZYAN_SUCCESS(ZydisEncoderDecodedInstructionToEncoderRequest(
            &decoded.instruction, decoded.operands.data(),
            decoded.instruction.operand_count_visible, &request))) {
        return false;
    }

    for (u8 index = 0; index < decoded.instruction.operand_count_visible; ++index) {
        const auto& operand = decoded.operands[index];
        if (operand.type == ZYDIS_OPERAND_TYPE_IMMEDIATE && operand.imm.is_relative) {
            ZyanU64 absolute_address{};
            if (!ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&decoded.instruction, &operand,
                                                       decoded.address, &absolute_address))) {
                return false;
            }
            request.operands[index].imm.u = absolute_address;
        } else if (operand.type == ZYDIS_OPERAND_TYPE_MEMORY &&
                   (operand.mem.base == ZYDIS_REGISTER_RIP ||
                    operand.mem.base == ZYDIS_REGISTER_EIP)) {
            ZyanU64 absolute_address{};
            if (!ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&decoded.instruction, &operand,
                                                       decoded.address, &absolute_address))) {
                return false;
            }
            request.operands[index].mem.displacement = static_cast<ZyanI64>(absolute_address);
        }
    }

    std::array<u8, ZYDIS_MAX_INSTRUCTION_LENGTH> encoded{};
    ZyanUSize encoded_size = encoded.size();
    if (!ZYAN_SUCCESS(ZydisEncoderEncodeInstructionAbsolute(
            &request, encoded.data(), &encoded_size,
            reinterpret_cast<ZyanU64>(generator.getCurr())))) {
        return false;
    }
    generator.db(encoded.data(), encoded_size);
    return true;
}

bool GenerateProtectedIndirectCall(const DecodedCodeInstruction& decoded,
                                   Xbyak::CodeGenerator& generator) {
    ASSERT(decoded.instruction.meta.category == ZYDIS_CATEGORY_CALL);
    const auto& target = decoded.operands[0];
    ASSERT(target.type == ZYDIS_OPERAND_TYPE_MEMORY && target.size == sizeof(uintptr_t) * CHAR_BIT);

    ZydisEncoderRequest request{};
    request.machine_mode = ZYDIS_MACHINE_MODE_LONG_64;
    request.mnemonic = ZYDIS_MNEMONIC_MOV;
    request.operand_count = 2;
    request.operands[0].type = ZYDIS_OPERAND_TYPE_REGISTER;
    request.operands[0].reg.value = ZYDIS_REGISTER_R11;

    ZydisEncoderRequest original_request{};
    if (!ZYAN_SUCCESS(ZydisEncoderDecodedInstructionToEncoderRequest(
            &decoded.instruction, decoded.operands.data(),
            decoded.instruction.operand_count_visible, &original_request))) {
        return false;
    }
    request.prefixes = original_request.prefixes & ZYDIS_ATTRIB_HAS_SEGMENT;
    request.address_size_hint = original_request.address_size_hint;
    request.operands[1] = original_request.operands[0];
    request.operands[1].mem.size = sizeof(uintptr_t);

    if (target.mem.base == ZYDIS_REGISTER_RIP || target.mem.base == ZYDIS_REGISTER_EIP) {
        ZyanU64 absolute_address{};
        if (!ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&decoded.instruction, &target, decoded.address,
                                                   &absolute_address))) {
            return false;
        }
        request.operands[1].mem.displacement = static_cast<ZyanI64>(absolute_address);
    }

    generator.lea(rsp, ptr[rsp - GuestRedZoneSize]);
    generator.push(r11);

    std::array<u8, ZYDIS_MAX_INSTRUCTION_LENGTH> encoded{};
    ZyanUSize encoded_size = encoded.size();
    if (!ZYAN_SUCCESS(ZydisEncoderEncodeInstructionAbsolute(
            &request, encoded.data(), &encoded_size,
            reinterpret_cast<ZyanU64>(generator.getCurr())))) {
        return false;
    }
    generator.db(encoded.data(), encoded_size);

    generator.xchg(r11, ptr[rsp]);
    generator.lea(rsp, ptr[rsp + GuestRedZoneSize + sizeof(uintptr_t)]);
    generator.call(ptr[rsp - GuestRedZoneSize - sizeof(uintptr_t)]);
    return true;
}

bool IsInPlaceMemoryPatch(ZydisMnemonic mnemonic) {
    return mnemonic == ZYDIS_MNEMONIC_MOVNTSS || mnemonic == ZYDIS_MNEMONIC_MOVNTSD;
}

const PatchInfo* FindMatchingPatch(const DecodedCodeInstruction& decoded) {
    const auto patches = Patches.find(decoded.instruction.mnemonic);
    if (patches == Patches.end()) {
        return nullptr;
    }
    const auto patch =
        std::ranges::find_if(patches->second, [&decoded](const PatchInfo& candidate) {
            return candidate.filter(decoded.operands.data());
        });
    return patch != patches->second.end() ? &*patch : nullptr;
}

} // namespace

using AddressRanges = std::vector<std::pair<uintptr_t, uintptr_t>>;

struct RdtscPatchStats {
    u32 relocated{};
    u32 relay{};
    u32 trapped{};
    u32 skipped{};

    u32 Total() const {
        return relocated + relay + trapped + skipped;
    }
};

static bool CanRelocateRdtscNeighbor(const DecodedCodeInstruction& decoded,
                                     bool allow_cpu_patches) {
    if (decoded.instruction.meta.category == ZYDIS_CATEGORY_SYSRET ||
        decoded.instruction.meta.category == ZYDIS_CATEGORY_INTERRUPT) {
        return false;
    }
    if (decoded.instruction.meta.category == ZYDIS_CATEGORY_SYSCALL && !allow_cpu_patches) {
        return false;
    }
    if (!allow_cpu_patches && ((decoded.instruction.attributes &
                                (ZYDIS_ATTRIB_HAS_SEGMENT_FS | ZYDIS_ATTRIB_HAS_SEGMENT_GS)) != 0 ||
                               FindMatchingPatch(decoded) != nullptr)) {
        return false;
    }
    return true;
}

static bool CanRelocateNeighbor(const DecodedCodeInstruction& decoded, bool rdtsc_only,
                                const std::map<uintptr_t, InstructionRewrite>& rewrite_sites) {
    return CanRelocateRdtscNeighbor(decoded,
                                    !rdtsc_only || rewrite_sites.contains(decoded.address));
}

static bool IsMandatoryStaticInstruction(const DecodedCodeInstruction& decoded) {
    return IsRdtscMnemonic(decoded.instruction.mnemonic) ||
           decoded.instruction.mnemonic == ZYDIS_MNEMONIC_SYSCALL ||
           IsInt44Instruction(decoded.instruction, decoded.operands.data());
}

static bool TryInstallRdtscTrap(PatchModule* module, uintptr_t address,
                                const ZydisDecodedInstruction& instruction,
                                const ZydisDecodedOperand* operands = nullptr) {
    const bool is_rdtsc = IsRdtscMnemonic(instruction.mnemonic);
    const bool is_syscall = instruction.mnemonic == ZYDIS_MNEMONIC_SYSCALL;
    const bool is_int44 = operands != nullptr && IsInt44Instruction(instruction, operands);
    if ((!is_rdtsc && !is_syscall && !is_int44) || instruction.length < 2) {
        return false;
    }
    auto& patch_gen = module->patch_gen;
    patch_gen.reset();
    patch_gen.setSize(address - reinterpret_cast<uintptr_t>(patch_gen.getCode()));
    patch_gen.db(0x0F);
    patch_gen.db(0x0B);
    patch_gen.nop(instruction.length - 2);

    auto* addr = reinterpret_cast<u8*>(address);
    if (instruction.mnemonic == ZYDIS_MNEMONIC_RDTSCP) {
        module->ud2_rdtscp.insert(addr);
    } else if (is_rdtsc) {
        module->ud2_rdtsc.insert(addr);
    } else if (is_syscall) {
        module->ud2_syscall.insert(addr);
    } else {
        module->ud2_int44.insert(addr);
    }
    module->patched.insert(addr);
    return true;
}

static void LogRdtscPatchSummary(u64 segment_addr, const RdtscPatchStats& stats) {
    if (stats.Total() == 0) {
        return;
    }
    LOG_INFO(Core, "Guest TSC at {:#x}: {} rdtsc ({} relocated, {} relay, {} trapped, {} skipped)",
             segment_addr, stats.Total(), stats.relocated, stats.relay, stats.trapped,
             stats.skipped);
}

static bool HasStaticPatchCandidate(uintptr_t function_start, uintptr_t function_end,
                                    bool rdtsc_only) {
    const auto* bytes = reinterpret_cast<const u8*>(function_start);
    const size_t size = function_end - function_start;
    for (size_t i = 0; i < size; ++i) {
        const u8 b = bytes[i];
        if (b == 0xCD && i + 1 < size && bytes[i + 1] == 0x44) {
            return true;
        }
        if (b == 0x0F && i + 1 < size) {
            const u8 next = bytes[i + 1];
            if (next == 0x31 || next == 0x05 ||
                (next == 0x01 && i + 2 < size && bytes[i + 2] == 0xF9)) {
                return true;
            }
            if (!rdtsc_only &&
                (next == 0x2B || next == 0x52 || next == 0x53 || next == 0x78 || next == 0x79)) {
                return true;
            }
        }
        if (rdtsc_only) {
            continue;
        }
        if (b == 0xC5 && i + 2 < size) {
            const u8 op = bytes[i + 2];
            if (op == 0x52 || op == 0x53 || op == 0xC2) {
                return true;
            }
        } else if (b == 0xC4 && i + 3 < size) {
            const u8 op = bytes[i + 3];
            if (op == 0x2C || op == 0x2D || op == 0x2E || op == 0x2F || op == 0x52 || op == 0x53 ||
                op == 0xC2) {
                return true;
            }
        }
#if !defined(_WIN32)
        if (b == 0x64) {
            return true;
        }
#endif
    }
    return false;
}

/// Applies the CPU patches to every function of the segment. If red_zone_protection is true,
/// the red-zone accesses of those functions are protected as well. If covered_ranges is not
/// null, it receives the sorted address ranges of the decoded instructions.
static RedZonePatchResult PatchSegmentStatically(u64 segment_addr, u64 segment_size,
                                                 std::span<const uintptr_t> function_starts,
                                                 bool red_zone_protection,
                                                 AddressRanges* covered_ranges,
                                                 bool rdtsc_only = false,
                                                 RdtscPatchStats* rdtsc_stats = nullptr) {
    RedZonePatchResult result{};
    auto module = GetContainingModule(reinterpret_cast<void*>(segment_addr));
    if (module == nullptr || function_starts.empty()) {
        return result;
    }

    const uintptr_t segment_end = segment_addr + segment_size;
    std::vector<uintptr_t> starts;
    starts.reserve(function_starts.size());
    for (const uintptr_t start : function_starts) {
        if (start >= segment_addr && start < segment_end) {
            starts.push_back(start);
        }
    }
    std::ranges::sort(starts);
    const auto unique_end = std::ranges::unique(starts).begin();
    starts.erase(unique_end, starts.end());

    std::unique_lock lock{module->mutex};
    for (size_t function_index = 0; function_index < starts.size(); ++function_index) {
        const uintptr_t function_start = starts[function_index];
        const uintptr_t function_end =
            function_index + 1 < starts.size() ? starts[function_index + 1] : segment_end;
        if (function_end <= function_start) {
            continue;
        }

        ++result.function_count;
        if (!red_zone_protection &&
            !HasStaticPatchCandidate(function_start, function_end, rdtsc_only)) {
            if (covered_ranges != nullptr) {
                if (!covered_ranges->empty() && function_start <= covered_ranges->back().second) {
                    covered_ranges->back().second =
                        std::max(covered_ranges->back().second, function_end);
                } else {
                    covered_ranges->emplace_back(function_start, function_end);
                }
            }
            continue;
        }
        auto function = DecodeFunction(function_start, function_end, segment_addr, segment_end);
        if (red_zone_protection) {
            AnalyzeRedZoneLiveness(function);
        }
        result.instruction_count += function.instructions.size();
        if (covered_ranges != nullptr) {
            // Functions and their instructions are visited in address order.
            for (const auto& [address, decoded] : function.instructions) {
                const uintptr_t end = address + decoded.instruction.length;
                if (!covered_ranges->empty() && address <= covered_ranges->back().second) {
                    covered_ranges->back().second = std::max(covered_ranges->back().second, end);
                } else {
                    covered_ranges->emplace_back(address, end);
                }
            }
        }

        std::map<uintptr_t, InstructionRewrite> rewrite_sites;

        // Apply existing instruction substitutions ahead of time now that only verified
        // instruction boundaries are being visited. Short trampoline patches are combined with
        // the relocation pass below.
        for (auto& [address, decoded] : function.instructions) {
            if (rdtsc_only && !IsMandatoryStaticInstruction(decoded)) {
                continue;
            }
            const PatchInfo* matching_patch = FindMatchingPatch(decoded);
            if (matching_patch == nullptr) {
                continue;
            }
            if (rdtsc_only) {
                rewrite_sites.emplace(address, InstructionRewrite{.cpu_patch = matching_patch});
                ++result.cpu_patch_instruction_count;
                continue;
            }
            const auto [patched, _] = TryPatch(reinterpret_cast<u8*>(address), module.get());
            result.inplace_cpu_patch_instruction_count += patched;
            if (IsInPlaceMemoryPatch(decoded.instruction.mnemonic)) {
                const RedZoneMask red_zone_live = decoded.red_zone_live;
                decoded = DecodeCodeInstruction(address, function_end);
                decoded.red_zone_live = red_zone_live;
            } else if (patched) {
                decoded = DecodeCodeInstruction(address, function_end);
                decoded.accesses_memory = false;
            } else if (matching_patch != nullptr && matching_patch->trampoline) {
                rewrite_sites.emplace(address, InstructionRewrite{.cpu_patch = matching_patch});
                ++result.cpu_patch_instruction_count;
            }
        }

        if (red_zone_protection && function.uses_red_zone) {
            ++result.red_zone_function_count;
            result.indirect_red_zone_function_count += function.has_indirect_branch;
            for (const auto& [address, decoded] : function.instructions) {
                if (!decoded.accesses_memory || !decoded.red_zone_live.any() ||
                    rewrite_sites.contains(address)) {
                    continue;
                }
                ++result.memory_instruction_count;
                if (decoded.instruction.length < NearJumpSize) {
                    ++result.short_memory_instruction_count;
                }
                if (decoded.instruction.meta.category == ZYDIS_CATEGORY_CALL &&
                    decoded.operands[0].type == ZYDIS_OPERAND_TYPE_MEMORY &&
                    decoded.operands[0].size == sizeof(uintptr_t) * CHAR_BIT &&
                    !IsStackPointerRegister(decoded.operands[0].mem.base) &&
                    !IsStackPointerRegister(decoded.operands[0].mem.index)) {
                    rewrite_sites[address] = {
                        .protect_red_zone = true,
                        .protected_indirect_call = true,
                    };
                    continue;
                }
                if (decoded.uses_stack_pointer && !decoded.replaces_stack_pointer) {
                    ++result.stack_dependent_memory_instruction_count;
                    continue;
                }
                if (decoded.instruction.meta.category == ZYDIS_CATEGORY_CALL ||
                    IsControlFlowTerminator(decoded.instruction)) {
                    ++result.control_flow_memory_instruction_count;
                    continue;
                }
                rewrite_sites[address].protect_red_zone = true;
            }
        }
        if (rewrite_sites.empty()) {
            continue;
        }

        struct RelocationSpan {
            std::vector<const DecodedCodeInstruction*> instructions;
            uintptr_t patch_start{};
            uintptr_t continuation{};
            size_t patch_size{};
        };

        const auto emit_span = [&](const RelocationSpan& span) -> std::optional<size_t> {
            const size_t trampoline_offset = module->trampoline_gen.getSize();
            if (module->trampoline_exhausted) {
                return std::nullopt;
            }
            try {
                for (const auto* decoded : span.instructions) {
                    const auto rewrite = rewrite_sites.find(decoded->address);
                    const bool protected_indirect_call =
                        rewrite != rewrite_sites.end() && rewrite->second.protected_indirect_call;
                    const bool protect_red_zone = rewrite != rewrite_sites.end() &&
                                                  rewrite->second.protect_red_zone &&
                                                  !protected_indirect_call;
                    if (protect_red_zone) {
                        module->trampoline_gen.lea(rsp, ptr[rsp - GuestRedZoneSize]);
                    }
                    if (protected_indirect_call) {
                        if (!GenerateProtectedIndirectCall(*decoded, module->trampoline_gen)) {
                            module->trampoline_gen.setSize(trampoline_offset);
                            return std::nullopt;
                        }
                    } else if (rewrite != rewrite_sites.end() &&
                               rewrite->second.cpu_patch != nullptr) {
                        rewrite->second.cpu_patch->generator(
                            reinterpret_cast<void*>(decoded->address), decoded->instruction,
                            decoded->operands.data(), module->trampoline_gen);
                    } else if (!EncodeRelocatedInstruction(*decoded, module->trampoline_gen)) {
                        module->trampoline_gen.setSize(trampoline_offset);
                        return std::nullopt;
                    }
                    if (protect_red_zone && !decoded->replaces_stack_pointer) {
                        module->trampoline_gen.lea(rsp, ptr[rsp + GuestRedZoneSize]);
                    }
                }
                if (!span.instructions.empty() &&
                    !IsControlFlowTerminator(span.instructions.back()->instruction)) {
                    module->trampoline_gen.jmp(reinterpret_cast<void*>(span.continuation));
                }
            } catch (const Xbyak::Error& error) {
                module->trampoline_gen.setSize(trampoline_offset);
                if (HandleTrampolineError(module.get(), error)) {
                    return std::nullopt;
                }
                throw;
            }
            return trampoline_offset;
        };

        const auto record_rewrites = [&](const RelocationSpan& span, bool is_relay = false) {
            for (const auto* decoded : span.instructions) {
                const auto rewrite = rewrite_sites.find(decoded->address);
                if (rewrite == rewrite_sites.end()) {
                    continue;
                }
                if (rewrite->second.protect_red_zone) {
                    ++result.patched_memory_instruction_count;
                }
                if (rewrite->second.cpu_patch != nullptr) {
                    ++result.patched_cpu_patch_instruction_count;
                    if (rdtsc_stats != nullptr && IsRdtscMnemonic(decoded->instruction.mnemonic)) {
                        if (is_relay) {
                            ++rdtsc_stats->relay;
                        } else {
                            ++rdtsc_stats->relocated;
                        }
                    }
                }
                module->patched.insert(reinterpret_cast<u8*>(decoded->address));
            }
        };

        std::vector<std::pair<uintptr_t, uintptr_t>> patched_spans;
        std::vector<uintptr_t> relay_slots;
        std::vector<uintptr_t> short_relay_slots;
        std::vector<uintptr_t> unresolved_sites;
        uintptr_t covered_until{};
        for (auto site_it = rewrite_sites.begin(); site_it != rewrite_sites.end(); ++site_it) {
            const uintptr_t site = site_it->first;
            if (site < covered_until) {
                continue;
            }

            const auto collect_forward_span = [&]() -> std::optional<RelocationSpan> {
                RelocationSpan span{.patch_start = site, .continuation = site};
                while (span.patch_size < NearJumpSize) {
                    const auto decoded_it = function.instructions.find(span.continuation);
                    if (decoded_it == function.instructions.end() ||
                        (span.continuation != site &&
                         function.branch_targets.contains(span.continuation))) {
                        return std::nullopt;
                    }

                    const auto& decoded = decoded_it->second;
                    if (!CanRelocateNeighbor(decoded, rdtsc_only, rewrite_sites)) {
                        return std::nullopt;
                    }
                    span.instructions.push_back(&decoded);
                    span.patch_size += decoded.instruction.length;
                    span.continuation += decoded.instruction.length;
                    if (span.patch_size < NearJumpSize &&
                        IsControlFlowTerminator(decoded.instruction)) {
                        return std::nullopt;
                    }
                }
                return span;
            };

            const auto collect_backward_span = [&]() -> std::optional<RelocationSpan> {
                const auto site_instruction = function.instructions.find(site);
                ASSERT(site_instruction != function.instructions.end());
                RelocationSpan span{
                    .instructions = {&site_instruction->second},
                    .patch_start = site,
                    .continuation = site + site_instruction->second.instruction.length,
                    .patch_size = site_instruction->second.instruction.length,
                };

                while (span.patch_size < NearJumpSize) {
                    const auto previous_end = function.instructions.lower_bound(span.patch_start);
                    if (previous_end == function.instructions.begin() ||
                        function.branch_targets.contains(span.patch_start)) {
                        return std::nullopt;
                    }

                    const auto previous = std::prev(previous_end);
                    const auto& decoded = previous->second;
                    if (previous->first + decoded.instruction.length != span.patch_start ||
                        previous->first < covered_until ||
                        IsControlFlowTerminator(decoded.instruction) ||
                        !CanRelocateNeighbor(decoded, rdtsc_only, rewrite_sites)) {
                        return std::nullopt;
                    }

                    span.instructions.insert(span.instructions.begin(), &decoded);
                    span.patch_start = previous->first;
                    span.patch_size += decoded.instruction.length;
                }
                return span;
            };

            std::optional<RelocationSpan> selected_span;
            std::optional<size_t> trampoline_offset;
            const auto& site_instruction = function.instructions.at(site);
            const bool can_relocate_neighbors = !function.has_indirect_branch;
            if (can_relocate_neighbors || site_instruction.instruction.length >= NearJumpSize) {
                auto forward_span = collect_forward_span();
                if (forward_span) {
                    trampoline_offset = emit_span(*forward_span);
                    if (trampoline_offset) {
                        selected_span = std::move(forward_span);
                    }
                }
            }
            if (!selected_span && can_relocate_neighbors) {
                if (auto backward_span = collect_backward_span()) {
                    trampoline_offset = emit_span(*backward_span);
                    if (trampoline_offset) {
                        selected_span = std::move(backward_span);
                    }
                }
            }
            if (!selected_span) {
                unresolved_sites.push_back(site);
                continue;
            }

            const auto& span = *selected_span;
            const auto* trampoline = module->trampoline_gen.getCode() + *trampoline_offset;

            auto& patch_gen = module->patch_gen;
            patch_gen.reset();
            patch_gen.setSize(span.patch_start - reinterpret_cast<uintptr_t>(patch_gen.getCode()));
            patch_gen.jmp(trampoline, Xbyak::CodeGenerator::LabelType::T_NEAR);
            patch_gen.nop(span.patch_size - NearJumpSize);

            record_rewrites(span);
            patched_spans.emplace_back(span.patch_start, span.continuation);
            if (span.patch_size >= NearJumpSize * 2) {
                relay_slots.push_back(span.patch_start + NearJumpSize);
            }
            if (span.patch_size >= NearJumpSize + ShortJumpSize) {
                short_relay_slots.push_back(span.patch_start + NearJumpSize);
            }
            covered_until = span.continuation;
        }

        const auto record_unsupported = [&](uintptr_t site) {
            const auto& rewrite = rewrite_sites.at(site);
            const auto& decoded = function.instructions.at(site);
            if (!rewrite.protect_red_zone &&
                TryInstallRdtscTrap(module.get(), site, decoded.instruction,
                                    decoded.operands.data())) {
                ++result.patched_cpu_patch_instruction_count;
                if (rdtsc_stats != nullptr && IsRdtscMnemonic(decoded.instruction.mnemonic)) {
                    ++rdtsc_stats->trapped;
                }
                return;
            }
            if (rewrite.cpu_patch != nullptr) {
                ++result.unsupported_cpu_patch_instruction_count;
                if (rdtsc_stats != nullptr && IsRdtscMnemonic(decoded.instruction.mnemonic)) {
                    ++rdtsc_stats->skipped;
                }
            }
            if (rewrite.protect_red_zone) {
                ++result.unrelocatable_memory_instruction_count;
            }
        };
        const auto overlaps_patched_span = [&patched_spans](uintptr_t start, uintptr_t end) {
            return std::ranges::any_of(patched_spans, [start, end](const auto& patched) {
                return start < patched.second && patched.first < end;
            });
        };

        for (const uintptr_t site : unresolved_sites) {
            if (module->patched.contains(reinterpret_cast<u8*>(site))) {
                continue;
            }

            const auto site_instruction = function.instructions.find(site);
            ASSERT(site_instruction != function.instructions.end());
            if (function.has_indirect_branch ||
                site_instruction->second.instruction.length < ShortJumpSize) {
                record_unsupported(site);
                continue;
            }

            const RelocationSpan site_span{
                .instructions = {&site_instruction->second},
                .patch_start = site,
                .continuation = site + site_instruction->second.instruction.length,
                .patch_size = site_instruction->second.instruction.length,
            };
            const size_t trampoline_start = module->trampoline_gen.getSize();
            const auto site_trampoline_offset = emit_span(site_span);
            if (!site_trampoline_offset) {
                record_unsupported(site);
                continue;
            }

            constexpr s64 ShortJumpMin = std::numeric_limits<s8>::min();
            constexpr s64 ShortJumpMax = std::numeric_limits<s8>::max();
            const auto relay_slot = std::ranges::find_if(relay_slots, [site](uintptr_t address) {
                const s64 displacement =
                    static_cast<s64>(address) - static_cast<s64>(site + ShortJumpSize);
                return displacement >= ShortJumpMin && displacement <= ShortJumpMax;
            });
            if (relay_slot != relay_slots.end()) {
                const auto* site_trampoline =
                    module->trampoline_gen.getCode() + *site_trampoline_offset;

                auto& patch_gen = module->patch_gen;
                patch_gen.reset();
                patch_gen.setSize(*relay_slot - reinterpret_cast<uintptr_t>(patch_gen.getCode()));
                patch_gen.jmp(site_trampoline, Xbyak::CodeGenerator::LabelType::T_NEAR);

                patch_gen.reset();
                patch_gen.setSize(site - reinterpret_cast<uintptr_t>(patch_gen.getCode()));
                patch_gen.jmp(reinterpret_cast<void*>(*relay_slot),
                              Xbyak::CodeGenerator::LabelType::T_SHORT);
                patch_gen.nop(site_span.patch_size - ShortJumpSize);

                record_rewrites(site_span, true);
                patched_spans.emplace_back(site_span.patch_start, site_span.continuation);
                std::erase(short_relay_slots, *relay_slot);
                relay_slots.erase(relay_slot);
                continue;
            }

            const auto find_host = [&](uintptr_t short_jump_address) {
                std::pair<std::optional<RelocationSpan>, std::optional<size_t>> result;
                const s64 minimum_host = static_cast<s64>(short_jump_address) +
                                         static_cast<s64>(ShortJumpSize) -
                                         static_cast<s64>(NearJumpSize) + ShortJumpMin;
                const s64 maximum_host = static_cast<s64>(short_jump_address) +
                                         static_cast<s64>(ShortJumpSize) -
                                         static_cast<s64>(NearJumpSize) + ShortJumpMax;

                auto candidate = function.instructions.lower_bound(
                    static_cast<uintptr_t>(std::max<s64>(minimum_host, 0)));
                for (; candidate != function.instructions.end() &&
                       static_cast<s64>(candidate->first) <= maximum_host;
                     ++candidate) {
                    RelocationSpan span{.patch_start = candidate->first,
                                        .continuation = candidate->first};
                    while (span.patch_size < NearJumpSize * 2) {
                        const auto instruction = function.instructions.find(span.continuation);
                        if (instruction == function.instructions.end() ||
                            (span.continuation != span.patch_start &&
                             function.branch_targets.contains(span.continuation))) {
                            span.instructions.clear();
                            break;
                        }
                        if (!CanRelocateNeighbor(instruction->second, rdtsc_only, rewrite_sites)) {
                            span.instructions.clear();
                            break;
                        }
                        span.instructions.push_back(&instruction->second);
                        span.patch_size += instruction->second.instruction.length;
                        span.continuation += instruction->second.instruction.length;
                        if (span.patch_size < NearJumpSize * 2 &&
                            IsControlFlowTerminator(instruction->second.instruction)) {
                            span.instructions.clear();
                            break;
                        }
                    }
                    if (span.instructions.empty() ||
                        !(span.continuation <= site ||
                          span.patch_start >= site_span.continuation) ||
                        overlaps_patched_span(span.patch_start, span.continuation)) {
                        continue;
                    }

                    const uintptr_t relay_address = span.patch_start + NearJumpSize;
                    const s64 displacement = static_cast<s64>(relay_address) -
                                             static_cast<s64>(short_jump_address + ShortJumpSize);
                    if (displacement < ShortJumpMin || displacement > ShortJumpMax) {
                        continue;
                    }

                    const auto offset = emit_span(span);
                    if (!offset) {
                        continue;
                    }
                    result.first = std::move(span);
                    result.second = offset;
                    break;
                }
                return result;
            };

            auto [host_span, host_trampoline_offset] = find_host(site);
            std::optional<uintptr_t> final_relay_slot;
            uintptr_t final_short_jump = site;
            std::map<uintptr_t, uintptr_t> relay_parent{{site, site}};
            std::vector<uintptr_t> relay_queue{site};
            for (size_t queue_index = 0;
                 !host_span && !final_relay_slot && queue_index < relay_queue.size();
                 ++queue_index) {
                const uintptr_t current = relay_queue[queue_index];
                if (current != site) {
                    if (std::ranges::find(relay_slots, current) != relay_slots.end()) {
                        final_relay_slot = current;
                        final_short_jump = relay_parent.at(current);
                        break;
                    }
                    const auto near_slot =
                        std::ranges::find_if(relay_slots, [current](uintptr_t address) {
                            const s64 displacement = static_cast<s64>(address) -
                                                     static_cast<s64>(current + ShortJumpSize);
                            return address != current && displacement >= ShortJumpMin &&
                                   displacement <= ShortJumpMax;
                        });
                    if (near_slot != relay_slots.end()) {
                        final_relay_slot = *near_slot;
                        final_short_jump = current;
                        break;
                    }

                    auto bridge_host = find_host(current);
                    if (bridge_host.first) {
                        host_span = std::move(bridge_host.first);
                        host_trampoline_offset = bridge_host.second;
                        final_short_jump = current;
                        break;
                    }
                }

                for (const uintptr_t slot : short_relay_slots) {
                    if (relay_parent.contains(slot)) {
                        continue;
                    }
                    const s64 displacement =
                        static_cast<s64>(slot) - static_cast<s64>(current + ShortJumpSize);
                    if (displacement < ShortJumpMin || displacement > ShortJumpMax) {
                        continue;
                    }
                    relay_parent.emplace(slot, current);
                    relay_queue.push_back(slot);
                }
            }

            if (!host_span && !final_relay_slot) {
                module->trampoline_gen.setSize(trampoline_start);
                record_unsupported(site);
                continue;
            }

            const auto* site_trampoline =
                module->trampoline_gen.getCode() + *site_trampoline_offset;
            auto& patch_gen = module->patch_gen;
            uintptr_t relay_address{};
            if (final_relay_slot) {
                relay_address = *final_relay_slot;
                patch_gen.reset();
                patch_gen.setSize(relay_address - reinterpret_cast<uintptr_t>(patch_gen.getCode()));
                patch_gen.jmp(site_trampoline, Xbyak::CodeGenerator::LabelType::T_NEAR);
                std::erase(relay_slots, relay_address);
                std::erase(short_relay_slots, relay_address);
            } else {
                ASSERT(host_span && host_trampoline_offset);
                const auto* host_trampoline =
                    module->trampoline_gen.getCode() + *host_trampoline_offset;
                relay_address = host_span->patch_start + NearJumpSize;

                patch_gen.reset();
                patch_gen.setSize(host_span->patch_start -
                                  reinterpret_cast<uintptr_t>(patch_gen.getCode()));
                patch_gen.jmp(host_trampoline, Xbyak::CodeGenerator::LabelType::T_NEAR);
                patch_gen.jmp(site_trampoline, Xbyak::CodeGenerator::LabelType::T_NEAR);
                patch_gen.nop(host_span->patch_size - NearJumpSize * 2);
            }

            uintptr_t jump_target = relay_address;
            while (final_short_jump != site) {
                patch_gen.reset();
                patch_gen.setSize(final_short_jump -
                                  reinterpret_cast<uintptr_t>(patch_gen.getCode()));
                patch_gen.jmp(reinterpret_cast<void*>(jump_target),
                              Xbyak::CodeGenerator::LabelType::T_SHORT);
                jump_target = final_short_jump;
                const auto parent = relay_parent.find(final_short_jump);
                ASSERT(parent != relay_parent.end());
                final_short_jump = parent->second;
                std::erase(relay_slots, jump_target);
                std::erase(short_relay_slots, jump_target);
            }

            patch_gen.reset();
            patch_gen.setSize(site - reinterpret_cast<uintptr_t>(patch_gen.getCode()));
            patch_gen.jmp(reinterpret_cast<void*>(jump_target),
                          Xbyak::CodeGenerator::LabelType::T_SHORT);
            patch_gen.nop(site_span.patch_size - ShortJumpSize);

            if (host_span) {
                record_rewrites(*host_span);
                patched_spans.emplace_back(host_span->patch_start, host_span->continuation);
                if (host_span->patch_size >= NearJumpSize * 3) {
                    relay_slots.push_back(host_span->patch_start + NearJumpSize * 2);
                }
                if (host_span->patch_size >= NearJumpSize * 2 + ShortJumpSize) {
                    short_relay_slots.push_back(host_span->patch_start + NearJumpSize * 2);
                }
            }
            record_rewrites(site_span, true);
            patched_spans.emplace_back(site_span.patch_start, site_span.continuation);
        }
    }
    return result;
}

/// Returns the start of the SSE4a instruction whose opcode is at the given address, or null if
/// the bytes before it are not the prefixes of one.
static u8* FindSSE4aInstructionStart(u8* opcode, const u8* lower_bound) {
    if (opcode[0] != 0x0F || (opcode[1] != 0x78 && opcode[1] != 0x79 && opcode[1] != 0x2B)) {
        return nullptr;
    }
    u8* start = opcode - 1;
    if (start >= lower_bound && (*start & 0xF0) == 0x40) {
        // REX prefix
        --start;
    }
    if (start < lower_bound || (*start != 0x66 && *start != 0xF2 && *start != 0xF3)) {
        return nullptr;
    }
    return start;
}

#if defined(__APPLE__)
/// Returns the start of the VEX encoded VCMPSS whose opcode is at the given address, or null if
/// the bytes before it are not its VEX prefix.
static u8* FindScalarCompareInstructionStart(u8* opcode, const u8* lower_bound) {
    if (opcode[0] != 0xC2) {
        return nullptr;
    }
    // Two byte VEX with L = 0 and the F3 implied prefix.
    if (opcode - 2 >= lower_bound && opcode[-2] == 0xC5 && (opcode[-1] & 0x7) == 0x2) {
        return opcode - 2;
    }
    // Three byte VEX in the 0F map with L = 0 and the F3 implied prefix.
    if (opcode - 3 >= lower_bound && opcode[-3] == 0xC4 && (opcode[-2] & 0x1F) == 0x1 &&
        (opcode[-1] & 0x7) == 0x2) {
        return opcode - 3;
    }
    return nullptr;
}
#endif

/// Patches the CPU instructions between covered_ranges in place, without relocating any.
/// The bytes after the last range are skipped, as they hold read-only data.
static void PatchUncoveredCpuInstructions(u64 segment_addr, const AddressRanges& covered_ranges,
                                          RedZonePatchResult& result) {
    auto module = GetContainingModule(reinterpret_cast<void*>(segment_addr));
    if (module == nullptr) {
        return;
    }
    std::unique_lock lock{module->mutex};

    const auto patch_gap = [&](uintptr_t gap_start, uintptr_t gap_end) {
        auto* const lower_bound = reinterpret_cast<u8*>(gap_start);
        for (uintptr_t address = gap_start; address + 2 <= gap_end; ++address) {
            u8* start = FindSSE4aInstructionStart(reinterpret_cast<u8*>(address), lower_bound);
#if defined(__APPLE__)
            if (start == nullptr) {
                start =
                    FindScalarCompareInstructionStart(reinterpret_cast<u8*>(address), lower_bound);
            }
#endif
            if (start == nullptr) {
                continue;
            }
            const auto decoded = DecodeCodeInstruction(reinterpret_cast<uintptr_t>(start), gap_end);
            if (decoded.instruction.length == 0 || FindMatchingPatch(decoded) == nullptr) {
                continue;
            }
            if (TryPatch(start, module.get()).first) {
                ++result.uncovered_inplace_cpu_patch_instruction_count;
            } else if (!IsInPlaceMemoryPatch(decoded.instruction.mnemonic)) {
                ++result.uncovered_unsupported_cpu_patch_instruction_count;
            }
            address = decoded.address + decoded.instruction.length - 1;
        }
    };

    uintptr_t cursor = segment_addr;
    for (const auto& [range_start, range_end] : covered_ranges) {
        if (range_start > cursor) {
            patch_gap(cursor, range_start);
        }
        cursor = std::max(cursor, range_end);
    }
}

static void PatchUncoveredRdtsc(u64 segment_addr, u64 segment_size,
                                const AddressRanges& covered_ranges, RdtscPatchStats& stats) {
    auto module = GetContainingModule(reinterpret_cast<void*>(segment_addr));
    if (module == nullptr || segment_size == 0) {
        return;
    }

    std::unique_lock lock{module->mutex};

    const auto scan_range = [&](uintptr_t range_start, uintptr_t range_end) {
        if (range_end <= range_start) {
            return;
        }
        const u64 range_size = range_end - range_start;
        const auto* bytes = reinterpret_cast<const u8*>(range_start);
        bool has_rdtsc_bytes = false;
        for (u64 i = 0; i + 1 < range_size; ++i) {
            if (bytes[i] == 0x0F &&
                (bytes[i + 1] == 0x31 ||
                 (i + 2 < range_size && bytes[i + 1] == 0x01 && bytes[i + 2] == 0xF9))) {
                has_rdtsc_bytes = true;
                break;
            }
        }
        if (!has_rdtsc_bytes) {
            return;
        }
        std::vector<u8> starts(range_size / 8 + 1);
        std::vector<u8> targets(range_size / 8 + 1);
        std::vector<uintptr_t> rdtscs;
        std::vector<uintptr_t> invalid;

        const auto test_bit = [&](const std::vector<u8>& bits, uintptr_t addr) {
            const u64 off = addr - range_start;
            return (bits[off >> 3] >> (off & 7)) & 1;
        };
        const auto set_bit = [&](std::vector<u8>& bits, uintptr_t addr) {
            const u64 off = addr - range_start;
            bits[off >> 3] |= static_cast<u8>(1u << (off & 7));
        };

        for (uintptr_t addr = range_start; addr < range_end;) {
            const auto decoded = DecodeCodeInstruction(addr, range_end);
            if (decoded.instruction.length == 0) {
                invalid.push_back(addr++);
                continue;
            }
            set_bit(starts, addr);
            if (IsRdtscMnemonic(decoded.instruction.mnemonic)) {
                rdtscs.push_back(addr);
            }
            const uintptr_t target = GetRelativeTarget(decoded);
            if (target >= range_start && target < range_end) {
                set_bit(targets, target);
            }
            addr += decoded.instruction.length;
        }

        if (rdtscs.empty()) {
            return;
        }

        const auto can_relocate = [](const DecodedCodeInstruction& decoded) {
            if (!CanRelocateRdtscNeighbor(decoded, IsRdtscMnemonic(decoded.instruction.mnemonic))) {
                return false;
            }
            return decoded.instruction.meta.branch_type == ZYDIS_BRANCH_TYPE_NONE ||
                   decoded.instruction.meta.category == ZYDIS_CATEGORY_RET ||
                   GetRelativeTarget(decoded) != 0;
        };

        constexpr size_t MaxInsns = 16;
        constexpr size_t MaxWindow = 32;
        constexpr uintptr_t DataMargin = 32;
        uintptr_t next_free = range_start;

        for (const uintptr_t rdtsc_addr : rdtscs) {
            if (rdtsc_addr < next_free) {
                ++stats.relocated;
                continue;
            }
            const auto first = DecodeCodeInstruction(rdtsc_addr, range_end);
            if (first.instruction.length == 0) {
                continue;
            }

            std::vector<DecodedCodeInstruction> window{first};
            size_t emit_count = 1;
            uintptr_t lo = rdtsc_addr;
            uintptr_t hi = rdtsc_addr + first.instruction.length;
            bool closed = false;

            while (hi - lo < NearJumpSize && hi < range_end && window.size() < MaxInsns &&
                   test_bit(starts, hi) && !test_bit(targets, hi)) {
                const auto next = DecodeCodeInstruction(hi, range_end);
                if (next.instruction.length == 0) {
                    break;
                }
                if (closed) {
                    if (next.instruction.mnemonic != ZYDIS_MNEMONIC_NOP &&
                        next.instruction.mnemonic != ZYDIS_MNEMONIC_INT3) {
                        break;
                    }
                    hi += next.instruction.length;
                    continue;
                }
                if (!can_relocate(next)) {
                    break;
                }
                window.push_back(next);
                emit_count = window.size();
                hi += next.instruction.length;
                if (next.instruction.meta.category == ZYDIS_CATEGORY_CALL) {
                    break;
                }
                closed = IsControlFlowTerminator(next.instruction);
            }

            while (hi - lo < NearJumpSize && lo > next_free && window.size() < MaxInsns &&
                   !test_bit(targets, lo) && !test_bit(targets, rdtsc_addr)) {
                uintptr_t prev = lo - 1;
                while (prev > next_free && lo - prev < 15 && !test_bit(starts, prev)) {
                    --prev;
                }
                if (!test_bit(starts, prev) || prev < next_free) {
                    break;
                }
                const auto insn = DecodeCodeInstruction(prev, lo);
                if (insn.instruction.length == 0 || prev + insn.instruction.length != lo ||
                    IsControlFlowTerminator(insn.instruction) ||
                    insn.instruction.meta.category == ZYDIS_CATEGORY_CALL || !can_relocate(insn)) {
                    break;
                }
                window.insert(window.begin(), insn);
                ++emit_count;
                lo = prev;
            }

            const auto inv_it =
                std::ranges::lower_bound(invalid, lo > DataMargin ? lo - DataMargin : uintptr_t{0});
            const bool near_data = inv_it != invalid.end() && *inv_it < hi + DataMargin;

            if (hi - lo < NearJumpSize || hi - lo > MaxWindow || near_data ||
                module->trampoline_exhausted) {
                ++stats.skipped;
                continue;
            }

            auto& trampoline_gen = module->trampoline_gen;
            const size_t trampoline_offset = trampoline_gen.getSize();
            const auto trampoline_ptr = trampoline_gen.getCurr();
            bool success = true;
            try {
                for (size_t i = 0; i < emit_count; ++i) {
                    const auto& decoded = window[i];
                    if (IsRdtscMnemonic(decoded.instruction.mnemonic)) {
                        GenerateScaledGuestRdtsc(reinterpret_cast<void*>(decoded.address),
                                                 decoded.instruction, decoded.operands.data(),
                                                 trampoline_gen);
                    } else if (!EncodeRelocatedInstruction(decoded, trampoline_gen)) {
                        success = false;
                        break;
                    }
                }
                if (success && !IsControlFlowTerminator(window[emit_count - 1].instruction)) {
                    trampoline_gen.jmp(reinterpret_cast<void*>(hi));
                }
            } catch (const Xbyak::Error& error) {
                trampoline_gen.setSize(trampoline_offset);
                HandleTrampolineError(module.get(), error);
                ++stats.skipped;
                continue;
            }

            if (!success) {
                trampoline_gen.setSize(trampoline_offset);
                ++stats.skipped;
                continue;
            }

            auto& patch_gen = module->patch_gen;
            patch_gen.reset();
            patch_gen.setSize(lo - reinterpret_cast<uintptr_t>(patch_gen.getCode()));
            patch_gen.jmp(trampoline_ptr, Xbyak::CodeGenerator::LabelType::T_NEAR);
            patch_gen.nop(hi - lo - NearJumpSize);

            for (size_t i = 0; i < emit_count; ++i) {
                if (IsRdtscMnemonic(window[i].instruction.mnemonic)) {
                    module->patched.insert(reinterpret_cast<u8*>(window[i].address));
                }
            }
            module->patched.insert(reinterpret_cast<u8*>(lo));
            ++stats.relocated;
            next_free = hi;
        }
    };

    if (covered_ranges.empty()) {
        scan_range(segment_addr, segment_addr + segment_size);
        return;
    }

    uintptr_t cursor = segment_addr;
    for (const auto& [range_start, range_end] : covered_ranges) {
        if (range_start > cursor) {
            scan_range(cursor, range_start);
        }
        cursor = std::max(cursor, range_end);
    }
}

RedZonePatchResult PatchRedZoneMemoryInstructions(u64 segment_addr, u64 segment_size,
                                                  std::span<const uintptr_t> function_starts) {
    AddressRanges covered_ranges;
    RdtscPatchStats stats{};
    auto result = PatchSegmentStatically(segment_addr, segment_size, function_starts, true,
                                         &covered_ranges, false, &stats);
    PatchUncoveredRdtsc(segment_addr, segment_size, covered_ranges, stats);
    LogRdtscPatchSummary(segment_addr, stats);
    return result;
}

RedZonePatchResult PatchCpuInstructionsStatically(u64 segment_addr, u64 segment_size,
                                                  std::span<const uintptr_t> function_starts) {
    AddressRanges covered_ranges;
    RdtscPatchStats stats{};
    auto result = PatchSegmentStatically(segment_addr, segment_size, function_starts, false,
                                         &covered_ranges, false, &stats);
    // The EH frame search table does not list every function of every module.
    PatchUncoveredCpuInstructions(segment_addr, covered_ranges, result);
    PatchUncoveredRdtsc(segment_addr, segment_size, covered_ranges, stats);
    LogRdtscPatchSummary(segment_addr, stats);
    return result;
}

void PatchGuestRdtsc(u64 segment_addr, u64 segment_size,
                     std::span<const uintptr_t> function_starts) {
    AddressRanges covered_ranges;
    RdtscPatchStats stats{};
    PatchSegmentStatically(segment_addr, segment_size, function_starts, false, &covered_ranges,
                           true, &stats);
    PatchUncoveredRdtsc(segment_addr, segment_size, covered_ranges, stats);
    LogRdtscPatchSummary(segment_addr, stats);
}

// ============================================================================
// End Windows static guest red-zone protection
// ============================================================================

static bool PatchesAccessViolationHandler(void* context, void* /* fault_address */) {
    return TryPatchJit(Common::GetRip(context));
}

static bool PatchesIllegalInstructionHandler(void* context) {
    void* code_address = Common::GetRip(context);
    if (TryExecuteScaledRdtscTrap(context, code_address) ||
        TryExecuteSyscallOrInt44Trap(context, code_address)) {
        return true;
    }
#if defined(_WIN32)
    // Windows static guest red-zone protection
    const bool inspect_short_cpu_patch =
        !WindowsGuestRedZoneProtection::IsStaticPatchingEnabled() ||
        GetContainingModule(code_address) != nullptr;
#else
    constexpr bool inspect_short_cpu_patch = true;
#endif
    if (inspect_short_cpu_patch && // Windows static guest red-zone protection
        Is4ByteExtrqOrInsertq(code_address)) {
        // The instruction is not big enough for a relative jump, don't try to patch it and pass it
        // to our illegal instruction interpreter directly
        return TryExecuteIllegalInstruction(context, code_address);
    } else {
        if (!TryPatchJit(code_address)) {
            ZydisDecodedInstruction instruction;
            ZydisDecodedOperand operands[ZYDIS_MAX_OPERAND_COUNT];
            const auto status =
                Common::Decoder::Instance()->decodeInstruction(instruction, operands, code_address);
            if (ZYAN_SUCCESS(status)) {
                const auto disassembled = Common::Decoder::Instance()->disassembleInst(
                    instruction, operands, std::bit_cast<u64>(code_address));
                LOG_ERROR(Core, "Failed to patch address {:x} -- mnemonic: {}, instruction: {}",
                          reinterpret_cast<u64>(code_address),
                          ZydisMnemonicGetString(instruction.mnemonic), disassembled);
            } else {
                LOG_ERROR(Core, "Failed to patch address {:x} -- mnemonic: (failed to decode)",
                          reinterpret_cast<u64>(code_address));
            }
            return false;
        }
    }

    return true;
}

static void PatchesInit() {
    if (!Patches.empty()) {
        auto* signals = Signals::Instance();
        // Should be called last.
        constexpr auto priority = std::numeric_limits<u32>::max();
        signals->RegisterAccessViolationHandler(PatchesAccessViolationHandler, priority);
        signals->RegisterIllegalInstructionHandler(PatchesIllegalInstructionHandler, priority);
    }
}

void RegisterPatchModule(void* module_ptr, u64 module_size, void* trampoline_area_ptr,
                         u64 trampoline_area_size) {
    std::call_once(init_flag, PatchesInit);

    const auto module_addr = reinterpret_cast<u64>(module_ptr);
    std::unique_lock lock{modules_mutex};
    modules.emplace(module_addr, std::make_shared<PatchModule>(
                                     static_cast<u8*>(module_ptr), module_size,
                                     static_cast<u8*>(trampoline_area_ptr), trampoline_area_size));
}

void UnregisterPatchModule(void* module_ptr) {
    std::shared_ptr<PatchModule> module;
    {
        std::unique_lock lock{modules_mutex};
        const auto entry = modules.find(reinterpret_cast<u64>(module_ptr));
        if (entry == modules.end()) {
            return;
        }
        module = std::move(entry->second);
        modules.erase(entry);
    }
    std::scoped_lock lock{module->mutex};
    module->registered = false;
}

void PrePatchInstructions(u64 segment_addr, u64 segment_size) {
#if !defined(_WIN32) && !defined(__APPLE__)
    // Linux and others have an FS segment pointing to valid memory, so continue to do full
    // ahead-of-time patching for now until a better solution is worked out.
    if (!Patches.empty()) {
        TryPatchAot(reinterpret_cast<void*>(segment_addr), segment_size);
    }
#endif
}

} // namespace Core
