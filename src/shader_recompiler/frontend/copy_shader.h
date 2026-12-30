// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <map>
#include <span>

#include "common/types.h"
#include "shader_recompiler/ir/attribute.h"

namespace Shader {

struct CopyShaderData {
    struct AttrExport {
        Shader::IR::Attribute attr{};
        u32 comp{0};
        bool is_packed{false};
        bool is_high{false};
    };

    std::map<u32, AttrExport> attr_map;
    u32 num_attrs{0};
    u32 output_vertices{0};
    u32 num_comps{0};
};

CopyShaderData ParseCopyShader(std::span<const u32> code);

} // namespace Shader
