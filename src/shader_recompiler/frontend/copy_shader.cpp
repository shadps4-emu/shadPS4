// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <bitset>
#include <numeric>
#include <optional>
#include <vector>
#include "common/logging/log.h"
#include "shader_recompiler/frontend/copy_shader.h"
#include "shader_recompiler/frontend/decode.h"
#include "shader_recompiler/ir/attribute.h"

namespace Shader {

static std::optional<s32> GetOperandValue(const Gcn::InstOperand& op,
                                          const std::array<s32, 256>& sources,
                                          const std::bitset<256>& sources_valid) {
    switch (op.field) {
    case Gcn::OperandField::ScalarGPR:
    case Gcn::OperandField::VccLo:
    case Gcn::OperandField::VccHi:
    case Gcn::OperandField::M0:
    case Gcn::OperandField::ExecLo:
    case Gcn::OperandField::ExecHi:
        if (op.code < sources.size() && sources_valid.test(op.code)) {
            return sources[op.code];
        }
        return std::nullopt;
    case Gcn::OperandField::ConstZero:
        return 0;
    case Gcn::OperandField::SignedConstIntPos:
        return static_cast<s32>(op.code) - Gcn::OperandFieldRange::SignedConstIntPosMin + 1;
    case Gcn::OperandField::SignedConstIntNeg:
        return -static_cast<s32>(op.code) + Gcn::OperandFieldRange::SignedConstIntNegMin - 1;
    case Gcn::OperandField::LiteralConst:
        return static_cast<s32>(op.code);
    default:
        return std::nullopt;
    }
}

CopyShaderData ParseCopyShader(std::span<const u32> code) {
    if (code.empty()) {
        return {};
    }

    constexpr u32 token_mov_vcchi = 0xBEEB03FF;
    if (code[0] != token_mov_vcchi) {
        LOG_WARNING(Render_Vulkan, "First copy shader instruction is not s_mov_b32 vcc_hi, #imm");
        return {};
    }

    Gcn::GcnCodeSlice code_slice{code.data(), code.data() + code.size()};
    Gcn::GcnDecodeContext decoder;

    struct VgprOffset {
        s32 lo{0};
        s32 hi{0};
        bool has_lo{false};
        bool has_hi{false};
        bool is_packed{false};
    };

    std::array<VgprOffset, 256> voffsets{};
    std::vector<u32> loaded_offsets;

    std::array<s32, 256> sources{};
    std::bitset<256> sources_valid{};

    CopyShaderData data{};
    auto last_attr{IR::Attribute::Position0};
    while (!code_slice.atEnd()) {
        auto inst = decoder.decodeInstruction(code_slice);
        switch (inst.opcode) {
        case Gcn::Opcode::S_LSHL_B32: {
            const auto src0 = GetOperandValue(inst.src[0], sources, sources_valid);
            const auto src1 = GetOperandValue(inst.src[1], sources, sources_valid);
            if (src0 && src1) {
                sources[inst.dst[0].code] =
                    static_cast<s32>(static_cast<u32>(*src0) << (*src1 & 0x1f));
                sources_valid.set(inst.dst[0].code);
            }
            break;
        }
        case Gcn::Opcode::S_LSHR_B32: {
            const auto src0 = GetOperandValue(inst.src[0], sources, sources_valid);
            const auto src1 = GetOperandValue(inst.src[1], sources, sources_valid);
            if (src0 && src1) {
                sources[inst.dst[0].code] =
                    static_cast<s32>(static_cast<u32>(*src0) >> (*src1 & 0x1f));
                sources_valid.set(inst.dst[0].code);
            }
            break;
        }
        case Gcn::Opcode::S_ASHR_I32: {
            const auto src0 = GetOperandValue(inst.src[0], sources, sources_valid);
            const auto src1 = GetOperandValue(inst.src[1], sources, sources_valid);
            if (src0 && src1) {
                sources[inst.dst[0].code] = *src0 >> (*src1 & 0x1f);
                sources_valid.set(inst.dst[0].code);
            }
            break;
        }
        case Gcn::Opcode::S_MOVK_I32: {
            sources[inst.dst[0].code] = static_cast<s16>(inst.control.sopk.simm);
            sources_valid.set(inst.dst[0].code);
            break;
        }
        case Gcn::Opcode::S_MOV_B32: {
            if (const auto src0 = GetOperandValue(inst.src[0], sources, sources_valid)) {
                sources[inst.dst[0].code] = *src0;
                sources_valid.set(inst.dst[0].code);
            }
            break;
        }
        case Gcn::Opcode::S_ADDK_I32: {
            sources[inst.dst[0].code] += static_cast<s16>(inst.control.sopk.simm);
            sources_valid.set(inst.dst[0].code);
            break;
        }
        case Gcn::Opcode::S_MULK_I32: {
            if (sources_valid.test(inst.dst[0].code)) {
                sources[inst.dst[0].code] *= static_cast<s16>(inst.control.sopk.simm);
            }
            break;
        }
        case Gcn::Opcode::S_ADD_I32:
        case Gcn::Opcode::S_ADD_U32: {
            const auto src0 = GetOperandValue(inst.src[0], sources, sources_valid);
            const auto src1 = GetOperandValue(inst.src[1], sources, sources_valid);
            if (src0 || src1) {
                sources[inst.dst[0].code] = static_cast<s32>(static_cast<u32>(src0.value_or(0)) +
                                                             static_cast<u32>(src1.value_or(0)));
                sources_valid.set(inst.dst[0].code);
            }
            break;
        }
        case Gcn::Opcode::S_SUB_I32:
        case Gcn::Opcode::S_SUB_U32: {
            const auto src0 = GetOperandValue(inst.src[0], sources, sources_valid);
            const auto src1 = GetOperandValue(inst.src[1], sources, sources_valid);
            if (src0 && src1) {
                sources[inst.dst[0].code] =
                    static_cast<s32>(static_cast<u32>(*src0) - static_cast<u32>(*src1));
                sources_valid.set(inst.dst[0].code);
            }
            break;
        }
        case Gcn::Opcode::S_MUL_I32: {
            const auto src0 = GetOperandValue(inst.src[0], sources, sources_valid);
            const auto src1 = GetOperandValue(inst.src[1], sources, sources_valid);
            if (src0 && src1) {
                sources[inst.dst[0].code] =
                    static_cast<s32>(static_cast<u32>(*src0) * static_cast<u32>(*src1));
                sources_valid.set(inst.dst[0].code);
            }
            break;
        }
        case Gcn::Opcode::S_AND_B32: {
            const auto src0 = GetOperandValue(inst.src[0], sources, sources_valid);
            const auto src1 = GetOperandValue(inst.src[1], sources, sources_valid);
            if (src0 && src1) {
                sources[inst.dst[0].code] = *src0 & *src1;
                sources_valid.set(inst.dst[0].code);
            }
            break;
        }
        case Gcn::Opcode::S_OR_B32: {
            const auto src0 = GetOperandValue(inst.src[0], sources, sources_valid);
            const auto src1 = GetOperandValue(inst.src[1], sources, sources_valid);
            if (src0 && src1) {
                sources[inst.dst[0].code] = *src0 | *src1;
                sources_valid.set(inst.dst[0].code);
            }
            break;
        }
        case Gcn::Opcode::S_XOR_B32: {
            const auto src0 = GetOperandValue(inst.src[0], sources, sources_valid);
            const auto src1 = GetOperandValue(inst.src[1], sources, sources_valid);
            if (src0 && src1) {
                sources[inst.dst[0].code] = *src0 ^ *src1;
                sources_valid.set(inst.dst[0].code);
            }
            break;
        }
        case Gcn::Opcode::S_NOT_B32: {
            if (const auto src0 = GetOperandValue(inst.src[0], sources, sources_valid)) {
                sources[inst.dst[0].code] = ~(*src0);
                sources_valid.set(inst.dst[0].code);
            }
            break;
        }
        case Gcn::Opcode::S_BFM_B32: {
            const auto src0 = GetOperandValue(inst.src[0], sources, sources_valid);
            const auto src1 = GetOperandValue(inst.src[1], sources, sources_valid);
            if (src0 && src1) {
                sources[inst.dst[0].code] =
                    static_cast<s32>(((1u << (*src0 & 0x1f)) - 1u) << (*src1 & 0x1f));
                sources_valid.set(inst.dst[0].code);
            }
            break;
        }
        case Gcn::Opcode::S_BFE_U32: {
            const auto src0 = GetOperandValue(inst.src[0], sources, sources_valid);
            const auto src1 = GetOperandValue(inst.src[1], sources, sources_valid);
            if (src0 && src1) {
                const u32 val = static_cast<u32>(*src0);
                const u32 ctrl = static_cast<u32>(*src1);
                const u32 shift = ctrl & 0x1f;
                const u32 width = (ctrl >> 16) & 0x7f;
                if (width == 0) {
                    sources[inst.dst[0].code] = 0;
                } else if (width >= 32) {
                    sources[inst.dst[0].code] = static_cast<s32>(val >> shift);
                } else {
                    sources[inst.dst[0].code] =
                        static_cast<s32>((val >> shift) & ((1u << width) - 1u));
                }
                sources_valid.set(inst.dst[0].code);
            }
            break;
        }
        case Gcn::Opcode::S_BFE_I32: {
            const auto src0 = GetOperandValue(inst.src[0], sources, sources_valid);
            const auto src1 = GetOperandValue(inst.src[1], sources, sources_valid);
            if (src0 && src1) {
                const u32 ctrl = static_cast<u32>(*src1);
                const u32 shift = ctrl & 0x1f;
                const u32 width = (ctrl >> 16) & 0x7f;
                if (width == 0) {
                    sources[inst.dst[0].code] = 0;
                } else if (width >= 32) {
                    sources[inst.dst[0].code] = *src0 >> shift;
                } else {
                    const s32 val = (*src0 >> shift) & static_cast<s32>((1u << width) - 1u);
                    const s32 sign_bit = 1 << (width - 1);
                    sources[inst.dst[0].code] = (val ^ sign_bit) - sign_bit;
                }
                sources_valid.set(inst.dst[0].code);
            }
            break;
        }
        case Gcn::Opcode::V_MOV_B32: {
            if (inst.dst[0].field == Gcn::OperandField::VectorGPR &&
                inst.dst[0].code < voffsets.size()) {
                if (inst.src[0].field == Gcn::OperandField::VectorGPR &&
                    inst.src[0].code < voffsets.size()) {
                    voffsets[inst.dst[0].code] = voffsets[inst.src[0].code];
                } else {
                    voffsets[inst.dst[0].code] = {};
                }
            }
            break;
        }
        case Gcn::Opcode::V_CVT_PKRTZ_F16_F32: {
            if (inst.dst[0].field != Gcn::OperandField::VectorGPR ||
                inst.dst[0].code >= voffsets.size()) {
                break;
            }
            VgprOffset next{};
            if (inst.src[0].field == Gcn::OperandField::VectorGPR &&
                inst.src[0].code < voffsets.size() && voffsets[inst.src[0].code].has_lo &&
                !voffsets[inst.src[0].code].is_packed) {
                next.lo = voffsets[inst.src[0].code].lo;
                next.has_lo = true;
            }
            if (inst.src[1].field == Gcn::OperandField::VectorGPR &&
                inst.src[1].code < voffsets.size() && voffsets[inst.src[1].code].has_lo &&
                !voffsets[inst.src[1].code].is_packed) {
                next.hi = voffsets[inst.src[1].code].lo;
                next.has_hi = true;
            }
            next.is_packed = next.has_lo || next.has_hi;
            voffsets[inst.dst[0].code] = next;
            break;
        }
        case Gcn::Opcode::EXP: {
            const auto& exp = inst.control.exp;
            const IR::Attribute semantic = static_cast<IR::Attribute>(exp.target);
            for (int i = 0; i < inst.src_count; ++i) {
                if ((exp.en & (1 << i)) == 0) {
                    continue;
                }
                if (inst.src[i].field == Gcn::OperandField::VectorGPR &&
                    inst.src[i].code < voffsets.size()) {
                    const auto& voff = voffsets[inst.src[i].code];
                    if (voff.has_lo) {
                        data.attr_map[static_cast<u32>(voff.lo)] = {semantic, static_cast<u32>(i),
                                                                    voff.is_packed, false};
                    }
                    if (voff.has_hi) {
                        data.attr_map[static_cast<u32>(voff.hi)] = {semantic, static_cast<u32>(i),
                                                                    true, true};
                    }
                    if ((voff.has_lo || voff.has_hi) && semantic > last_attr) {
                        last_attr = semantic;
                    }
                }
            }
            break;
        }
        case Gcn::Opcode::BUFFER_LOAD_DWORD: {
            const u32 vreg = inst.src[1].code;
            s32 base_offset = inst.control.mubuf.offset;
            if (inst.src[3].field != Gcn::OperandField::ConstZero) {
                base_offset += GetOperandValue(inst.src[3], sources, sources_valid).value_or(0);
            }
            if (vreg < voffsets.size()) {
                voffsets[vreg] = {.lo = base_offset, .has_lo = true, .is_packed = false};
            }
            if (base_offset >= 0) {
                loaded_offsets.push_back(static_cast<u32>(base_offset));
            }
            data.num_comps++;
            break;
        }
        default:
            break;
        }
    }

    if (!IsPosition(last_attr)) {
        data.num_attrs = static_cast<u32>(last_attr) - static_cast<u32>(IR::Attribute::Param0) + 1;
    }
    if (loaded_offsets.size() > 1) {
        std::ranges::sort(loaded_offsets);
        u32 comp_stride = 0;
        for (size_t i = 1; i < loaded_offsets.size(); ++i) {
            const u32 diff = loaded_offsets[i] - loaded_offsets[i - 1];
            if (diff > 0) {
                comp_stride = std::gcd(comp_stride, diff);
            }
        }
        if (comp_stride >= 64) {
            data.output_vertices = comp_stride / 64;
        }
    }

    return data;
}

} // namespace Shader
