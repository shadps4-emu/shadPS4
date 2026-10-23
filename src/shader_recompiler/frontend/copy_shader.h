// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <map>
#include <span>
#include <vector>

#include "common/types.h"
#include "shader_recompiler/ir/attribute.h"

namespace Shader {

struct StreamoutBufferBinding {
    u32 sgpr_base{};
    u32 user_data_slot{};
    u32 table_offset{};
    bool from_table{};
    bool valid{};
};

struct XfbOutput {
    u32 ring_offset{};
    u32 buffer{};
    u32 byte_offset{};
    u32 stream{};
    IR::Attribute attr{IR::Attribute::Position0};
    u32 comp{};
};

struct CopyShaderData {
    std::map<u32, std::pair<Shader::IR::Attribute, u32>> attr_map;
    std::vector<XfbOutput> xfb_outputs;
    std::array<StreamoutBufferBinding, 4> so_buffers{};
    u32 xfb_streams_mask{0};
    u32 num_attrs{0};
    u32 output_vertices{0};
    u32 num_comps{0};
};

CopyShaderData ParseCopyShader(std::span<const u32> code);

} // namespace Shader
