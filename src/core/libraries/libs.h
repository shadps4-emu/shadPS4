// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <deque>
#include <memory>
#include <mutex>
#include <ranges>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include <boost/pfr/core.hpp>

#include "common/assert.h"
#include "common/types.h"
#include "core/libraries/host_call.h"

namespace Libraries {

enum class HleExportType {
    Function,
    Object,
    Tls,
    NoType,
};

struct HleExport {
    const char* nid{};
    u64 address{};
    HleExportType type{HleExportType::Function};
};

struct HleImport {
    std::string_view nid;
    VAddr* target{};
    HleExportType type{HleExportType::Function};
};

template <size_t N>
struct NidString {
    char value[N]{};

    constexpr NidString(const char (&nid)[N]) {
        std::copy_n(nid, N, value);
    }
};

template <auto Target, NidString Nid>
struct Symbol;

template <typename Return, typename... Args, PS4_SYSV_ABI Return (*Function)(Args...),
          NidString Nid>
struct Symbol<Function, Nid> {
    static constexpr auto nid = Nid;
    static constexpr auto type = HleExportType::Function;
    mutable VAddr target{};

    Return operator()(Args... args) const {
        const VAddr resolved = Core::ResolveHleImportTarget(&target);
        ASSERT(resolved != 0);
        const auto previous_target = Core::g_host_import_target;
        Core::g_host_import_target = resolved;
        SCOPE_EXIT {
            Core::g_host_import_target = previous_target;
        };
        return reinterpret_cast<decltype(Function)>(resolved)(std::forward<Args>(args)...);
    }
};

template <typename T, T* Object, NidString Nid>
    requires(!std::is_function_v<T>)
struct Symbol<Object, Nid> {
    static constexpr auto nid = Nid;
    static constexpr auto type = HleExportType::Object;
    mutable VAddr target{};

    T& Get() const {
        const VAddr resolved = Core::ResolveHleImportTarget(&target);
        ASSERT(resolved != 0);
        return *reinterpret_cast<T*>(resolved);
    }
};

struct HleImportTable {
    std::string_view module;
    std::string_view library;
    u16 version;
    std::shared_ptr<void> storage;
    std::vector<HleImport> entries;
};

struct HleLibraryDefinition {
    std::string_view name;
    std::string_view module;
    u16 version{1};
    std::vector<HleExport> exports;

    template <auto Target, bool PosixToOrbis = false>
    void Export(const char* nid) {
        if constexpr (std::is_function_v<std::remove_pointer_t<decltype(Target)>>) {
            exports.emplace_back(nid, HleFunctionAddress<Target, PosixToOrbis>(),
                                 HleExportType::Function);
        } else {
            static_assert(!PosixToOrbis, "PosixToOrbis is only valid for functions");
            exports.emplace_back(nid, reinterpret_cast<VAddr>(Target), HleExportType::Object);
        }
    }

    template <auto Function>
    void ExportOrbis(const char* nid) {
        Export<Function, true>(nid);
    }
};

using HleProcessEntry = void (*)(VAddr stack_base);
using HleModuleInit = PS4_SYSV_ABI s32 (*)(u64, const void*, void*);

struct HleModuleDefinition {
    std::string_view name;
    std::deque<HleLibraryDefinition> libraries;
    HleModuleInit dt_init{};
    HleProcessEntry entry{};
    std::vector<HleImportTable> imports;
    mutable bool imports_bound{};

    explicit HleModuleDefinition(std::string_view name_) : name{name_} {}

    template <typename Table>
    Table& AddImports(std::string_view module, std::string_view library, u16 version) {
        static Table shared_table{};
        auto& result = shared_table;
        std::vector<HleImport> entries;
        boost::pfr::for_each_field(result, [&](auto& slot) {
            using Slot = std::remove_reference_t<decltype(slot)>;
            entries.push_back({Slot::nid.value, &slot.target, Slot::type});
        });
        imports.push_back({
            .module = module,
            .library = library,
            .version = version,
            .storage = {&shared_table, +[](void*) {}},
            .entries = std::move(entries),
        });
        return result;
    }

    HleLibraryDefinition& AddLibrary(std::string_view name, u16 version, std::string_view module) {
        const auto it = std::ranges::find_if(libraries, [&](const auto& library) {
            return library.name == name && library.version == version && library.module == module;
        });
        if (it != libraries.end()) {
            return *it;
        }
        libraries.push_back(HleLibraryDefinition{
            .name = name,
            .module = module,
            .version = version,
        });
        return libraries.back();
    }
};

using HleInitDef = void (*)(HleModuleDefinition& module);

struct HleSysModule {
    std::string_view module_name;
    HleInitDef callback;
};

class HleModuleRegistry {
public:
    bool IsEmpty() const {
        std::scoped_lock lock{m_mutex};
        return m_modules.empty();
    }

    template <typename Filter>
    void CopyFrom(const HleModuleRegistry& source, Filter&& include_module) {
        if (this == &source) {
            return;
        }
        std::scoped_lock lock{m_mutex, source.m_mutex};
        for (const auto& module : source.m_modules) {
            if (!include_module(module.name)) {
                continue;
            }
            if (std::ranges::find(m_modules, module.name, &HleModuleDefinition::name) !=
                m_modules.end()) {
                continue;
            }
            auto& copy = m_modules.emplace_back(module);
            copy.imports_bound = false;
        }
    }

    HleModuleDefinition& RegisterModule(std::string_view name, HleInitDef callback) {
        std::scoped_lock lock{m_mutex};
        ASSERT(!name.contains("."));
        if (auto it = std::ranges::find(m_modules, name, &HleModuleDefinition::name);
            it != m_modules.end()) {
            return *it;
        }
        auto& module = m_modules.emplace_back(name);
        callback(module);
        return module;
    }

    const HleModuleDefinition* FindModule(std::string_view name) const {
        if (const auto dot = name.rfind('.'); dot != std::string_view::npos) {
            name.remove_suffix(name.size() - dot);
        }
        std::scoped_lock lock{m_mutex};
        const auto find_exact = [&](std::string_view target) -> const HleModuleDefinition* {
            const auto it = std::ranges::find(m_modules, target, &HleModuleDefinition::name);
            return it == m_modules.end() ? nullptr : &*it;
        };
        if (const auto* exact = find_exact(name)) {
            return exact;
        }
        for (const std::string_view suffix : {"ForNeoMode", "ForNeo", "_padebug", "_debug"}) {
            if (name.ends_with(suffix)) {
                auto base = name;
                base.remove_suffix(suffix.size());
                if (const auto* match = find_exact(base)) {
                    return match;
                }
            }
        }
        return nullptr;
    }

private:
    mutable std::mutex m_mutex;
    std::deque<HleModuleDefinition> m_modules;
};

void InitHLELibs(HleModuleRegistry& hle_modules);
bool IsCompositeHleEnabled();
bool IsHleLibraryModule(std::string_view module_name);
bool IsSystemModuleLleAllowed(std::string_view module_name);
const HleModuleDefinition* FindOrRegisterHleModule(HleModuleRegistry& hle_modules,
                                                   std::string_view module_name);

} // namespace Libraries
