// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <initializer_list>
#include <map>
#include "shader_recompiler/ir/basic_block.h"
#include "shader_recompiler/ir/operand_helper.h"
#include "shader_recompiler/ir/shared_memory.h"
#include "shader_recompiler/ir/value.h"

namespace Shader::IR {

Block::Block(Common::ObjectPool<Inst>& inst_pool_) : inst_pool{&inst_pool_} {}

Block::~Block() = default;

void Block::AppendNewInst(Opcode op, std::initializer_list<Value> args) {
    PrependNewInst(end(), op, args);
}

Block::iterator Block::PrependNewInst(iterator insertion_point, const Inst& base_inst) {
    Inst* const inst{inst_pool->Create(base_inst)};
    inst->SetParent(this);
    return instructions.insert(insertion_point, *inst);
}

Block::iterator Block::PrependNewInst(iterator insertion_point, Opcode op,
                                      std::initializer_list<Value> args, u32 flags) {
    Inst* const inst{inst_pool->Create(op, flags)};
    inst->SetParent(this);
    const auto result_it{instructions.insert(insertion_point, *inst)};

    if (inst->NumArgs() != args.size()) {
        UNREACHABLE_MSG("Invalid number of arguments {} in {}", args.size(), op);
    }
    std::ranges::for_each(args, [inst, index = size_t{0}](const Value& arg) mutable {
        inst->SetArg(index, arg);
        ++index;
    });
    return result_it;
}

void Block::AddBranch(Block* block) {
    if (std::ranges::find(imm_successors, block) != imm_successors.end()) {
        UNREACHABLE_MSG("Successor already inserted");
    }
    if (std::ranges::find(block->imm_predecessors, this) != block->imm_predecessors.end()) {
        UNREACHABLE_MSG("Predecessor already inserted");
    }
    imm_successors.push_back(block);
    block->imm_predecessors.push_back(this);
}

static std::string BlockToIndex(const std::map<const Block*, size_t>& block_to_index,
                                Block* block) {
    if (const auto it{block_to_index.find(block)}; it != block_to_index.end()) {
        return fmt::format("{{Block ${}}}", it->second);
    }
    return fmt::format("$<unknown block {:016x}>", reinterpret_cast<u64>(block));
}

static size_t InstIndex(std::map<const Inst*, size_t>& inst_to_index, size_t& inst_index,
                        const Inst* inst) {
    const auto [it, is_inserted]{inst_to_index.emplace(inst, inst_index + 1)};
    if (is_inserted) {
        ++inst_index;
    }
    return it->second;
}

static std::string ArgToIndex(std::map<const Inst*, size_t>& inst_to_index, size_t& inst_index,
                              const Value& arg) {
    if (arg.IsEmpty()) {
        return "<null>";
    }
    if (!arg.IsImmediate()) {
        return fmt::format("%{}", InstIndex(inst_to_index, inst_index, arg.Inst()));
    }
    switch (arg.Type()) {
    case Type::U1:
        return fmt::format("#{}", arg.U1() ? "true" : "false");
    case Type::U8:
        return fmt::format("#{}", arg.U8());
    case Type::U16:
        return fmt::format("#{}", arg.U16());
    case Type::U32:
        return fmt::format("#{}", arg.U32());
    case Type::U64:
        return fmt::format("#{}", arg.U64());
    case Type::F32:
        return fmt::format("#{}", arg.F32());
    case Type::ScalarReg:
        return fmt::format("{}", arg.ScalarReg());
    case Type::VectorReg:
        return fmt::format("{}", arg.VectorReg());
    case Type::VirtualReg:
        return fmt::format("{}", arg.VirtualReg());
    case Type::Attribute:
        return fmt::format("{}", arg.Attribute());
    case Type::Patch:
        return fmt::format("{}", arg.Patch());
    default:
        return "<unknown immediate type>";
    }
}

static std::string RegTagInfo(const RegTag tag) {
    switch (tag.type) {
    case RegType::ScalarReg:
        return fmt::format("{}", tag.sreg);
    case RegType::VectorReg:
        return fmt::format("{}", tag.vreg);
    case RegType::VirtualReg:
        return fmt::format("{}", tag.reg);
    case RegType::GotoVariable:
        return fmt::format("GOTO{}", tag.index);
    case RegType::VccLo:
        return "VCC_LO";
    case RegType::VccHi:
        return "VCC_HI";
    case RegType::Exec:
        return "EXEC";
    case RegType::Scc:
        return "SCC";
    case RegType::M0:
        return "M0";
    default:
        UNREACHABLE();
    }
}

std::string DumpBlock(const Block& block) {
    size_t inst_index{0};
    std::map<const Inst*, size_t> inst_to_index;
    return DumpBlock(block, {}, inst_to_index, inst_index);
}

std::string DumpBlock(const Block& block, const std::map<const Block*, size_t>& block_to_index,
                      std::map<const Inst*, size_t>& inst_to_index, size_t& inst_index) {
    std::string ret{"Block"};
    if (const auto it{block_to_index.find(&block)}; it != block_to_index.end()) {
        ret += fmt::format(" ${}", it->second);
    }
    ret += " predecessors [";
    for (auto* block : block.ImmPredecessors()) {
        const auto it{block_to_index.find(block)};
        ASSERT(it != block_to_index.end());
        ret += fmt::format("${}, ", it->second);
    }
    if (!block.ImmPredecessors().empty()) {
        ret.pop_back();
        ret.pop_back();
    }
    ret += "]\n";
    for (const Inst& inst : block) {
        const Opcode op{inst.GetOpcode()};
        ret += fmt::format("[{:016x}] ", reinterpret_cast<u64>(&inst));
        if (TypeOf(op) != Type::Void) {
            ret += fmt::format("%{:<5} = {}", InstIndex(inst_to_index, inst_index, &inst), op);
        } else {
            ret += fmt::format("         {}", op); // '%00000 = ' -> 1 + 5 + 3 = 9 spaces
        }

        auto maybe_shared_scratch = [](IR::Opcode op) {
            switch (op) {
            case IR::Opcode::LoadSharedU16:
            case IR::Opcode::LoadSharedU32:
            case IR::Opcode::LoadSharedU64:
            case IR::Opcode::PredicatedWriteSharedU32:
            case IR::Opcode::WriteSharedU16:
            case IR::Opcode::WriteSharedU32:
            case IR::Opcode::WriteSharedU64:
                return true;
            default:
                return false;
            }
        };

        if (op == Opcode::ImageSampleRaw) {
            ret += fmt::format(" (flags={:#x}) ", inst.Flags<u32>());
        } else if (op == Opcode::ReadConst || op == Opcode::ReadConstBuffer) {
            const auto info = inst.Flags<BufferInstInfo>();
            const bool is_touch = IR::IsReadConstAddressTouched(&inst);
            const u16 offset = IR::GetFlatBufferOffset(&inst);
            ret += fmt::format(" (sharp_source={}, userdatabuf_off={:#x}, touch_buf={}) ",
                               bool(info.sharp_source), offset, is_touch);
        } else if (maybe_shared_scratch(op)) {
            const auto info = inst.Flags<SharedMemory::Flags>();
            if (info.is_scratch) {
                ret += " (scratch)";
            }
        }
        const size_t arg_count{inst.NumArgs()};
        for (size_t arg_index = 0; arg_index < arg_count; ++arg_index) {
            const Value arg{inst.Arg(arg_index)};
            const std::string arg_str{ArgToIndex(inst_to_index, inst_index, arg)};
            ret += arg_index != 0 ? ", " : " ";
            if (op == Opcode::Phi) {
                ret += fmt::format("[ {}, {} ]", arg_str,
                                   BlockToIndex(block_to_index, inst.PhiBlock(arg_index)));
            } else {
                ret += arg_str;
            }
            if (op != Opcode::Phi) {
                const Type actual_type{arg.Type()};
                const Type expected_type{ArgTypeOf(op, arg_index)};
                if (!AreTypesCompatible(actual_type, expected_type)) {
                    ret += fmt::format("<type error: {} != {}>", actual_type, expected_type);
                }
            }
        }
        if (TypeOf(op) != Type::Void) {
            ret += fmt::format(" (uses: {})", inst.UseCount());
            if (auto tag = inst.GetRegTag()) {
                ret += fmt::format(" (tag: {})", RegTagInfo(tag));
            }
            if (op == Opcode::Phi) {
                ret += fmt::format(" (scc{})", inst.scc_index);
            }
            ret += '\n';
        } else {
            ret += '\n';
        }
    }
    return ret;
}

} // namespace Shader::IR
