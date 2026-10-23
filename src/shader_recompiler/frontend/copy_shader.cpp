// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <bitset>
#include "common/logging/log.h"
#include "shader_recompiler/frontend/copy_shader.h"
#include "shader_recompiler/frontend/decode.h"
#include "shader_recompiler/ir/attribute.h"

namespace Shader {

static s32 GetOperandValue(const Gcn::InstOperand& op, const std::array<s32, 256>& sources,
                           const std::bitset<256>& sources_valid) {
    switch (op.field) {
    case Gcn::OperandField::ScalarGPR:
    case Gcn::OperandField::VccLo:
    case Gcn::OperandField::VccHi:
    case Gcn::OperandField::M0:
    case Gcn::OperandField::ExecLo:
    case Gcn::OperandField::ExecHi:
        return (op.code < sources.size() && sources_valid.test(op.code)) ? sources[op.code] : 0;
    case Gcn::OperandField::ConstZero:
        return 0;
    case Gcn::OperandField::SignedConstIntPos:
        return static_cast<s32>(op.code) - Gcn::OperandFieldRange::SignedConstIntPosMin + 1;
    case Gcn::OperandField::SignedConstIntNeg:
        return -static_cast<s32>(op.code) + Gcn::OperandFieldRange::SignedConstIntNegMin - 1;
    case Gcn::OperandField::LiteralConst:
        return static_cast<s32>(op.code);
    default:
        return 0;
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

    std::array<s32, 256> offsets{};
    std::bitset<256> offsets_valid{};

    std::array<s32, 256> sources{};
    std::bitset<256> sources_valid{};

    struct SmrdLoadOrigin {
        u32 base_sgpr{};
        u32 byte_offset{};
        bool valid{};
    };
    std::array<SmrdLoadOrigin, 128> smrd_origins{};
    std::array<u32, 4> so_srsrc_slots{};
    u32 so_slot_count{0};
    u32 stream_id_sgpr{0xFFFFFFFFu};
    u32 current_stream{0};

    CopyShaderData data{};
    const auto find_or_assign_so_buffer = [&](u32 srsrc_sgpr) -> u32 {
        for (u32 i = 0; i < so_slot_count; ++i) {
            if (so_srsrc_slots[i] == srsrc_sgpr) {
                return i;
            }
        }
        u32 slot = so_slot_count;
        if (srsrc_sgpr < smrd_origins.size() && smrd_origins[srsrc_sgpr].valid) {
            const u32 table_slot = smrd_origins[srsrc_sgpr].byte_offset / 16u;
            if (table_slot < 4u && !data.so_buffers[table_slot].valid) {
                slot = table_slot;
            }
        }
        if (slot >= 4u) {
            return 0u;
        }
        if (slot >= so_slot_count) {
            so_slot_count = slot + 1u;
        }
        so_srsrc_slots[slot] = srsrc_sgpr;
        auto& binding = data.so_buffers[slot];
        binding.sgpr_base = srsrc_sgpr;
        if (srsrc_sgpr < smrd_origins.size() && smrd_origins[srsrc_sgpr].valid) {
            binding.user_data_slot = smrd_origins[srsrc_sgpr].base_sgpr;
            binding.table_offset = smrd_origins[srsrc_sgpr].byte_offset;
            binding.from_table = true;
        } else {
            binding.user_data_slot = srsrc_sgpr;
            binding.from_table = false;
        }
        binding.valid = true;
        return slot;
    };
    auto last_attr{IR::Attribute::Position0};
    while (!code_slice.atEnd()) {
        auto inst = decoder.decodeInstruction(code_slice);
        switch (inst.opcode) {
        case Gcn::Opcode::S_LSHL_B32: {
            const auto src0 =
                static_cast<u32>(GetOperandValue(inst.src[0], sources, sources_valid));
            const auto src1 = GetOperandValue(inst.src[1], sources, sources_valid) & 0x1f;
            sources[inst.dst[0].code] = static_cast<s32>(src0 << src1);
            sources_valid.set(inst.dst[0].code);
            break;
        }
        case Gcn::Opcode::S_LSHR_B32: {
            const auto src0 =
                static_cast<u32>(GetOperandValue(inst.src[0], sources, sources_valid));
            const auto src1 = GetOperandValue(inst.src[1], sources, sources_valid) & 0x1f;
            sources[inst.dst[0].code] = static_cast<s32>(src0 >> src1);
            sources_valid.set(inst.dst[0].code);
            break;
        }
        case Gcn::Opcode::S_ASHR_I32: {
            const auto src0 = GetOperandValue(inst.src[0], sources, sources_valid);
            const auto src1 = GetOperandValue(inst.src[1], sources, sources_valid) & 0x1f;
            sources[inst.dst[0].code] = src0 >> src1;
            sources_valid.set(inst.dst[0].code);
            break;
        }
        case Gcn::Opcode::S_MOVK_I32: {
            sources[inst.dst[0].code] = static_cast<s16>(inst.control.sopk.simm);
            sources_valid.set(inst.dst[0].code);
            break;
        }
        case Gcn::Opcode::S_MOV_B32: {
            sources[inst.dst[0].code] = GetOperandValue(inst.src[0], sources, sources_valid);
            sources_valid.set(inst.dst[0].code);
            break;
        }
        case Gcn::Opcode::S_ADDK_I32: {
            sources[inst.dst[0].code] += static_cast<s16>(inst.control.sopk.simm);
            sources_valid.set(inst.dst[0].code);
            break;
        }
        case Gcn::Opcode::S_MULK_I32: {
            sources[inst.dst[0].code] *= static_cast<s16>(inst.control.sopk.simm);
            sources_valid.set(inst.dst[0].code);
            break;
        }
        case Gcn::Opcode::S_ADD_I32:
        case Gcn::Opcode::S_ADD_U32: {
            const auto src0 =
                static_cast<u32>(GetOperandValue(inst.src[0], sources, sources_valid));
            const auto src1 =
                static_cast<u32>(GetOperandValue(inst.src[1], sources, sources_valid));
            sources[inst.dst[0].code] = static_cast<s32>(src0 + src1);
            sources_valid.set(inst.dst[0].code);
            break;
        }
        case Gcn::Opcode::S_SUB_I32:
        case Gcn::Opcode::S_SUB_U32: {
            const auto src0 =
                static_cast<u32>(GetOperandValue(inst.src[0], sources, sources_valid));
            const auto src1 =
                static_cast<u32>(GetOperandValue(inst.src[1], sources, sources_valid));
            sources[inst.dst[0].code] = static_cast<s32>(src0 - src1);
            sources_valid.set(inst.dst[0].code);
            break;
        }
        case Gcn::Opcode::S_MUL_I32: {
            const auto src0 =
                static_cast<u32>(GetOperandValue(inst.src[0], sources, sources_valid));
            const auto src1 =
                static_cast<u32>(GetOperandValue(inst.src[1], sources, sources_valid));
            sources[inst.dst[0].code] = static_cast<s32>(src0 * src1);
            sources_valid.set(inst.dst[0].code);
            break;
        }
        case Gcn::Opcode::S_AND_B32: {
            sources[inst.dst[0].code] = GetOperandValue(inst.src[0], sources, sources_valid) &
                                        GetOperandValue(inst.src[1], sources, sources_valid);
            sources_valid.set(inst.dst[0].code);
            break;
        }
        case Gcn::Opcode::S_OR_B32: {
            sources[inst.dst[0].code] = GetOperandValue(inst.src[0], sources, sources_valid) |
                                        GetOperandValue(inst.src[1], sources, sources_valid);
            sources_valid.set(inst.dst[0].code);
            break;
        }
        case Gcn::Opcode::S_XOR_B32: {
            sources[inst.dst[0].code] = GetOperandValue(inst.src[0], sources, sources_valid) ^
                                        GetOperandValue(inst.src[1], sources, sources_valid);
            sources_valid.set(inst.dst[0].code);
            break;
        }
        case Gcn::Opcode::S_NOT_B32: {
            sources[inst.dst[0].code] = ~GetOperandValue(inst.src[0], sources, sources_valid);
            sources_valid.set(inst.dst[0].code);
            break;
        }
        case Gcn::Opcode::S_BFM_B32: {
            const auto src0 = GetOperandValue(inst.src[0], sources, sources_valid) & 0x1f;
            const auto src1 = GetOperandValue(inst.src[1], sources, sources_valid) & 0x1f;
            sources[inst.dst[0].code] = static_cast<s32>(((1u << src0) - 1u) << src1);
            sources_valid.set(inst.dst[0].code);
            break;
        }
        case Gcn::Opcode::S_BFE_U32: {
            const auto src0 =
                static_cast<u32>(GetOperandValue(inst.src[0], sources, sources_valid));
            const auto src1 =
                static_cast<u32>(GetOperandValue(inst.src[1], sources, sources_valid));
            const u32 shift = src1 & 0x1f;
            const u32 width = (src1 >> 16) & 0x7f;
            // On GCN (GFX7), stream_id is bits [25:24] of the system streamout_config SGPR.
            if (shift == 24 && width == 2 && inst.dst[0].field == Gcn::OperandField::ScalarGPR) {
                stream_id_sgpr = inst.dst[0].code;
            }
            if (width == 0) {
                sources[inst.dst[0].code] = 0;
            } else if (width >= 32) {
                sources[inst.dst[0].code] = static_cast<s32>(src0 >> shift);
            } else {
                sources[inst.dst[0].code] =
                    static_cast<s32>((src0 >> shift) & ((1u << width) - 1u));
            }
            sources_valid.set(inst.dst[0].code);
            break;
        }
        case Gcn::Opcode::S_CMP_EQ_U32:
        case Gcn::Opcode::S_CMP_EQ_I32: {
            if (stream_id_sgpr != 0xFFFFFFFFu) {
                if (inst.src[0].field == Gcn::OperandField::ScalarGPR &&
                    inst.src[0].code == stream_id_sgpr) {
                    const u32 val =
                        static_cast<u32>(GetOperandValue(inst.src[1], sources, sources_valid));
                    if (val < 4u) {
                        current_stream = val;
                    }
                } else if (inst.src[1].field == Gcn::OperandField::ScalarGPR &&
                           inst.src[1].code == stream_id_sgpr) {
                    const u32 val =
                        static_cast<u32>(GetOperandValue(inst.src[0], sources, sources_valid));
                    if (val < 4u) {
                        current_stream = val;
                    }
                }
            }
            break;
        }
        case Gcn::Opcode::S_LOAD_DWORDX4:
        case Gcn::Opcode::S_BUFFER_LOAD_DWORDX4: {
            const u32 dst_sgpr = inst.dst[0].code;
            if (dst_sgpr < smrd_origins.size() && inst.control.smrd.imm) {
                smrd_origins[dst_sgpr] = {
                    .base_sgpr = inst.src[0].code * 2u,
                    .byte_offset = inst.control.smrd.offset * 4u,
                    .valid = true,
                };
            }
            break;
        }
        case Gcn::Opcode::S_BFE_I32: {
            const auto src0 = GetOperandValue(inst.src[0], sources, sources_valid);
            const auto src1 =
                static_cast<u32>(GetOperandValue(inst.src[1], sources, sources_valid));
            const u32 shift = src1 & 0x1f;
            const u32 width = (src1 >> 16) & 0x7f;
            if (width == 0) {
                sources[inst.dst[0].code] = 0;
            } else if (width >= 32) {
                sources[inst.dst[0].code] = src0 >> shift;
            } else {
                const s32 val = (src0 >> shift) & static_cast<s32>((1u << width) - 1u);
                const s32 sign_bit = 1 << (width - 1);
                sources[inst.dst[0].code] = (val ^ sign_bit) - sign_bit;
            }
            sources_valid.set(inst.dst[0].code);
            break;
        }
        case Gcn::Opcode::V_MOV_B32: {
            if (inst.dst[0].code < offsets.size() && inst.src[0].code < offsets.size() &&
                offsets_valid.test(inst.src[0].code)) {
                offsets[inst.dst[0].code] = offsets[inst.src[0].code];
                offsets_valid.set(inst.dst[0].code);
            }
            break;
        }
        case Gcn::Opcode::EXP: {
            const auto& exp = inst.control.exp;
            const IR::Attribute semantic = static_cast<IR::Attribute>(exp.target);
            for (int i = 0; i < inst.src_count; ++i) {
                if ((exp.en & (1 << i)) == 0) {
                    continue;
                }
                if (inst.src[i].code < offsets.size() && offsets_valid.test(inst.src[i].code)) {
                    const auto ofs = offsets[inst.src[i].code];
                    data.attr_map[ofs] = {semantic, i};
                    if (semantic > last_attr) {
                        last_attr = semantic;
                    }
                }
            }
            break;
        }
        case Gcn::Opcode::BUFFER_LOAD_DWORD:
        case Gcn::Opcode::BUFFER_LOAD_DWORDX2:
        case Gcn::Opcode::BUFFER_LOAD_DWORDX3:
        case Gcn::Opcode::BUFFER_LOAD_DWORDX4: {
            const u32 count = inst.control.mubuf.count;
            s32 base_offset = inst.control.mubuf.offset;
            if (inst.src[3].field != Gcn::OperandField::ConstZero) {
                base_offset += GetOperandValue(inst.src[3], sources, sources_valid);
            }
            for (u32 i = 0; i < count; ++i) {
                const u32 vreg = inst.src[1].code + i;
                if (vreg < offsets.size()) {
                    offsets[vreg] = base_offset + static_cast<s32>(i * sizeof(u32));
                    offsets_valid.set(vreg);
                }
            }
            data.num_comps += count;
            break;
        }
        case Gcn::Opcode::TBUFFER_LOAD_FORMAT_X:
        case Gcn::Opcode::TBUFFER_LOAD_FORMAT_XY:
        case Gcn::Opcode::TBUFFER_LOAD_FORMAT_XYZ:
        case Gcn::Opcode::TBUFFER_LOAD_FORMAT_XYZW: {
            const u32 count = inst.control.mtbuf.count;
            s32 base_offset = inst.control.mtbuf.offset;
            if (inst.src[3].field != Gcn::OperandField::ConstZero) {
                base_offset += GetOperandValue(inst.src[3], sources, sources_valid);
            }
            for (u32 i = 0; i < count; ++i) {
                const u32 vreg = inst.src[1].code + i;
                if (vreg < offsets.size()) {
                    offsets[vreg] = base_offset + static_cast<s32>(i * sizeof(u32));
                    offsets_valid.set(vreg);
                }
            }
            data.num_comps += count;
            break;
        }
        case Gcn::Opcode::BUFFER_STORE_DWORD:
        case Gcn::Opcode::BUFFER_STORE_DWORDX2:
        case Gcn::Opcode::BUFFER_STORE_DWORDX3:
        case Gcn::Opcode::BUFFER_STORE_DWORDX4: {
            const u32 count = inst.control.mubuf.count;
            const u32 srsrc_sgpr = inst.src[2].code * 4u;
            const u32 buf_slot = find_or_assign_so_buffer(srsrc_sgpr);
            const u32 base_byte_ofs = static_cast<u32>(inst.control.mubuf.offset);
            for (u32 i = 0; i < count; ++i) {
                const u32 vreg = inst.src[1].code + i;
                if (vreg < offsets.size() && offsets_valid.test(vreg)) {
                    data.xfb_outputs.push_back({
                        .ring_offset = static_cast<u32>(offsets[vreg]),
                        .buffer = buf_slot,
                        .byte_offset = base_byte_ofs + i * static_cast<u32>(sizeof(u32)),
                        .stream = current_stream,
                    });
                    data.xfb_streams_mask |= (1u << current_stream);
                }
            }
            break;
        }
        case Gcn::Opcode::TBUFFER_STORE_FORMAT_X:
        case Gcn::Opcode::TBUFFER_STORE_FORMAT_XY:
        case Gcn::Opcode::TBUFFER_STORE_FORMAT_XYZ:
        case Gcn::Opcode::TBUFFER_STORE_FORMAT_XYZW: {
            const u32 count = inst.control.mtbuf.count;
            const u32 srsrc_sgpr = inst.src[2].code * 4u;
            const u32 buf_slot = find_or_assign_so_buffer(srsrc_sgpr);
            const u32 base_byte_ofs = static_cast<u32>(inst.control.mtbuf.offset);
            for (u32 i = 0; i < count; ++i) {
                const u32 vreg = inst.src[1].code + i;
                if (vreg < offsets.size() && offsets_valid.test(vreg)) {
                    data.xfb_outputs.push_back({
                        .ring_offset = static_cast<u32>(offsets[vreg]),
                        .buffer = buf_slot,
                        .byte_offset = base_byte_ofs + i * static_cast<u32>(sizeof(u32)),
                        .stream = current_stream,
                    });
                    data.xfb_streams_mask |= (1u << current_stream);
                }
            }
            break;
        }
        default:
            break;
        }
    }

    u32 next_param = !IsPosition(last_attr) ? static_cast<u32>(last_attr) -
                                                  static_cast<u32>(IR::Attribute::Param0) + 1u
                                            : 0u;
    u32 next_comp = 0u;
    u32 current_param_stream = 0xFFFFFFFFu;
    for (auto& xfb : data.xfb_outputs) {
        if (auto it = data.attr_map.find(xfb.ring_offset); it != data.attr_map.end()) {
            xfb.attr = it->second.first;
            xfb.comp = it->second.second;
        } else {
            if (next_comp != 0u && xfb.stream != current_param_stream) {
                next_comp = 0u;
                ++next_param;
            }
            if (next_param < IR::NumParams) {
                const auto attr = IR::Attribute::Param0 + next_param;
                data.attr_map[xfb.ring_offset] = {attr, next_comp};
                xfb.attr = attr;
                xfb.comp = next_comp;
                current_param_stream = xfb.stream;
                if (attr > last_attr) {
                    last_attr = attr;
                }
                if (++next_comp == 4u) {
                    next_comp = 0u;
                    ++next_param;
                }
            }
        }
    }

    if (!IsPosition(last_attr)) {
        data.num_attrs = static_cast<u32>(last_attr) - static_cast<u32>(IR::Attribute::Param0) + 1;
    }
    if (data.attr_map.size() > 1) {
        const auto it = data.attr_map.begin();
        const u32 comp_stride = std::next(it)->first - it->first;
        if (comp_stride >= 64) {
            data.output_vertices = comp_stride / 64;
        }
    }

    return data;
}

} // namespace Shader
