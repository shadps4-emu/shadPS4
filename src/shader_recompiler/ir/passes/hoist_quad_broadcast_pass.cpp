// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "shader_recompiler/ir/program.h"

namespace Shader::Optimization {

void HoistQuadBroadcastPass(IR::Program& program) {
    for (IR::Block* const block : program.blocks) {
        for (auto it = block->begin(); it != block->end();) {
            IR::Inst& inst = *it++;
            if (inst.GetOpcode() != IR::Opcode::QuadBroadcast) {
                continue;
            }
            // Lanes that are inactive where the broadcast runs give an undefined value.
            IR::Inst* const def = inst.Arg(0).TryInst();
            IR::Block* const def_block = def ? def->GetParent() : block;
            if (def_block == block) {
                continue;
            }
            auto pos = IR::Block::InstructionList::s_iterator_to(*def);
            do {
                ++pos;
            } while (pos != def_block->end() && pos->GetOpcode() == IR::Opcode::Phi);
            block->Instructions().erase(IR::Block::InstructionList::s_iterator_to(inst));
            def_block->Instructions().insert(pos, inst);
            inst.SetParent(def_block);
        }
    }
}

} // namespace Shader::Optimization
