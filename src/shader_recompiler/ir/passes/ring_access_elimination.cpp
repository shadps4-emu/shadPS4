// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <map>
#include <utility>
#include "common/assert.h"
#include "shader_recompiler/ir/ir_emitter.h"
#include "shader_recompiler/ir/opcodes.h"
#include "shader_recompiler/ir/operand_helper.h"
#include "shader_recompiler/ir/position.h"
#include "shader_recompiler/ir/program.h"
#include "shader_recompiler/ir/reg.h"
#include "shader_recompiler/recompiler.h"
#include "shader_recompiler/runtime_info.h"

namespace Shader::Optimization {

void RingAccessElimination(const IR::Program& program, const RuntimeInfo& runtime_info) {
    auto& info = program.info;

    const auto& ForEachInstruction = [&](auto func) {
        for (IR::Block* block : program.blocks) {
            for (IR::Inst& inst : block->Instructions()) {
                IR::IREmitter ir{*block, IR::Block::InstructionList::s_iterator_to(inst)};
                func(ir, inst);
            }
        }
    };

    switch (program.info.hw_stage) {
    case HwStage::Local: {
        ForEachInstruction([=](IR::IREmitter& ir, IR::Inst& inst) {
            const auto opcode = inst.GetOpcode();
            switch (opcode) {
            case IR::Opcode::WriteSharedU64:
            case IR::Opcode::WriteSharedU32: {
                bool is_composite = opcode == IR::Opcode::WriteSharedU64;
                u32 num_components = opcode == IR::Opcode::WriteSharedU32 ? 1 : 2;

                ASSERT(inst.Arg(0).IsImmediate());

                u32 offset = inst.Arg(0).U32();
                IR::Value data =
                    is_composite ? ir.UnpackUint2x32(IR::U64{inst.Arg(1)}) : inst.Arg(1);
                for (s32 i = 0; i < num_components; i++) {
                    const auto attrib = IR::Attribute::Param0 + (offset / 16);
                    const auto comp = (offset / 4) % 4;
                    const IR::U32 value =
                        IR::U32{is_composite ? ir.CompositeExtract(data, i) : data};
                    ir.SetAttribute(attrib, ir.BitCast<IR::F32, IR::U32>(value), comp);
                    offset += 4;
                }
                inst.Invalidate();
                break;
            }
            default:
                break;
            }
        });
        break;
    }
    case HwStage::Export: {
        ForEachInstruction([=](IR::IREmitter& ir, IR::Inst& inst) {
            const auto opcode = inst.GetOpcode();
            switch (opcode) {
            case IR::Opcode::StoreBufferU32: {
                const auto info = inst.Flags<IR::BufferInstInfo>();
                if (!info.system_coherent || !info.globally_coherent) {
                    break;
                }

                const auto offset = inst.Flags<IR::BufferInstInfo>().inst_offset.Value();
                ASSERT(offset < runtime_info.hw.es.vertex_data_size * 4);
                const auto data = ir.BitCast<IR::F32>(IR::U32{inst.Arg(2)});
                const auto attrib =
                    IR::Value{offset < 16 ? IR::Attribute::Position0
                                          : IR::Attribute::Param0 + (offset / 16 - 1)};
                const u32 comp = (offset / 4) % 4;

                inst.ReplaceOpcode(IR::Opcode::SetAttribute);
                inst.ClearArgs();
                inst.SetArg(0, attrib);
                inst.SetArg(1, data);
                inst.SetArg(2, ir.Imm32(comp));
                break;
            }
            default:
                break;
            }
        });
        break;
    }
    case HwStage::Geometry: {
        const auto& gs_info = runtime_info.hw.gs;
        info.gs_copy_data = Shader::ParseCopyShader(gs_info.vs_copy);

        u32 dwords_per_vertex = gs_info.out_vertex_data_size;
        if (info.gs_copy_data.num_comps && info.gs_copy_data.num_comps > dwords_per_vertex) {
            LOG_WARNING(Render_Vulkan,
                        "VERT_ITEMSIZE {} is different than actual number of dwords per vertex {}",
                        dwords_per_vertex, info.gs_copy_data.num_comps);
            dwords_per_vertex = info.gs_copy_data.num_comps;
        }

        const auto emit_attr = [&](IR::IREmitter& ir, IR::Attribute attr, u32 comp,
                                   const IR::F32& value) {
            if (IsPosition(attr)) {
                ExportPosition(ir, gs_info, false, attr, comp, value);
            } else {
                ir.SetAttribute(attr, value, comp);
            }
        };

        const auto emit_packed = [&](IR::IREmitter& ir, IR::Attribute attr, u32 comp,
                                     const IR::F32& lo, const IR::F32& hi) {
            const IR::F32 packed = ir.BitCast<IR::F32>(
                ir.Pack2x16(AmdGpu::NumberFormat::Float, ir.CompositeConstruct(lo, hi)));
            emit_attr(ir, attr, comp, packed);
        };

        struct PackedHalf {
            IR::F32 value;
            bool is_high{false};
        };
        std::map<std::pair<IR::Attribute, u32>, PackedHalf> pending_packed;

        const auto flush_packed = [&](IR::IREmitter& ir) {
            for (const auto& [slot, half] : pending_packed) {
                const IR::F32 zero = ir.Imm32(0.0f);
                const IR::F32 lo = half.is_high ? zero : half.value;
                const IR::F32 hi = half.is_high ? half.value : zero;
                emit_packed(ir, slot.first, slot.second, lo, hi);
            }
            pending_packed.clear();
        };

        for (IR::Block* block : program.blocks) {
            for (IR::Inst& inst : block->Instructions()) {
                IR::IREmitter ir{*block, IR::Block::InstructionList::s_iterator_to(inst)};
                const auto opcode = inst.GetOpcode();
                switch (opcode) {
                case IR::Opcode::LoadBufferU32: {
                    const auto info = inst.Flags<IR::BufferInstInfo>();
                    if (!info.system_coherent || !info.globally_coherent) {
                        break;
                    }

                    const auto vertex_id = (info.index_enable ? IR::GetBufferIndexArg(&inst)
                                                              : IR::GetBufferVOffsetArg(&inst))
                                               .U32() >>
                                           2;
                    const auto soffset = IR::GetBufferSOffsetArg(&inst);
                    const auto bucket = soffset.U32() / 256u;
                    const auto attrib = bucket < 4 ? IR::Attribute::Position0
                                                   : IR::Attribute::Param0 + (bucket / 4 - 1);
                    const auto comp = bucket % 4;

                    auto attr_value = ir.GetAttribute(attrib, comp, vertex_id);
                    inst.ReplaceOpcode(IR::Opcode::BitCastU32F32);
                    inst.ClearArgs();
                    inst.SetArg(0, attr_value);
                    break;
                }
                case IR::Opcode::StoreBufferU32: {
                    const auto buffer_info = inst.Flags<IR::BufferInstInfo>();
                    if (!buffer_info.system_coherent || !buffer_info.globally_coherent) {
                        break;
                    }

                    const auto offset = inst.Flags<IR::BufferInstInfo>().inst_offset.Value();
                    const auto data = ir.BitCast<IR::F32>(IR::U32{inst.Arg(2)});
                    const auto comp_vertices = info.gs_copy_data.output_vertices
                                                   ? info.gs_copy_data.output_vertices
                                                   : gs_info.output_vertices;
                    const auto out_vertices = gs_info.output_vertices
                                                  ? gs_info.output_vertices
                                                  : info.gs_copy_data.output_vertices;
                    const auto output_size = out_vertices * dwords_per_vertex * sizeof(u32);

                    if (comp_vertices == 0 || output_size == 0) {
                        inst.Invalidate();
                        break;
                    }

                    const auto comp_ofs = comp_vertices * sizeof(u32);
                    const auto vc_read_ofs = (((offset / comp_ofs) * comp_ofs) % output_size) * 16u;
                    const auto& it = info.gs_copy_data.attr_map.find(vc_read_ofs);
                    ASSERT(it != info.gs_copy_data.attr_map.cend());
                    const auto& export_info = it->second;

                    inst.Invalidate();
                    if (!export_info.is_packed) {
                        emit_attr(ir, export_info.attr, export_info.comp, data);
                        break;
                    }

                    const auto key = std::pair{export_info.attr, export_info.comp};
                    auto [it_half, inserted] = pending_packed.emplace(
                        key, PackedHalf{.value = data, .is_high = export_info.is_high});
                    if (inserted) {
                        break;
                    }
                    if (it_half->second.is_high == export_info.is_high) {
                        it_half->second.value = data;
                        break;
                    }

                    const IR::F32 lo = export_info.is_high ? it_half->second.value : data;
                    const IR::F32 hi = export_info.is_high ? data : it_half->second.value;
                    emit_packed(ir, export_info.attr, export_info.comp, lo, hi);
                    pending_packed.erase(it_half);
                    break;
                }
                case IR::Opcode::EmitVertex:
                case IR::Opcode::EmitPrimitive: {
                    flush_packed(ir);
                    break;
                }
                default:
                    break;
                }
            }
            if (!pending_packed.empty()) {
                IR::IREmitter ir{*block, block->end()};
                flush_packed(ir);
            }
        }
        break;
    }
    default:
        break;
    }
}

} // namespace Shader::Optimization
