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
    VAddr target{};

    Return operator()(Args... args) const {
        ASSERT(target != 0);
        const auto previous_target = Core::g_host_import_target;
        Core::g_host_import_target = target;
        SCOPE_EXIT {
            Core::g_host_import_target = previous_target;
        };
        return reinterpret_cast<decltype(Function)>(target)(std::forward<Args>(args)...);
    }
};

template <typename T, T* Object, NidString Nid>
    requires(!std::is_function_v<T>)
struct Symbol<Object, Nid> {
    static constexpr auto nid = Nid;
    static constexpr auto type = HleExportType::Object;
    VAddr target{};

    T& Get() const {
        ASSERT(target != 0);
        return *reinterpret_cast<T*>(target);
    }
};

struct HleImportTable {
    std::string_view module;
    std::string_view library;
    u16 version;
    std::unique_ptr<void, void (*)(void*)> storage;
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

    template <typename Table>
    Table& AddImports(std::string_view module, std::string_view library, u16 version) {
        auto table = std::make_unique<Table>();
        auto& result = *table;
        std::vector<HleImport> entries;
        boost::pfr::for_each_field(result, [&](auto& slot) {
            using Slot = std::remove_reference_t<decltype(slot)>;
            entries.push_back({Slot::nid.value, &slot.target, Slot::type});
        });
        imports.push_back({
            .module = module,
            .library = library,
            .version = version,
            .storage = {table.release(),
                        +[](void* storage) { delete static_cast<Table*>(storage); }},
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
    void RegisterModule(HleModuleDefinition definition) {
        std::erase_if(definition.libraries,
                      [](const auto& library) { return library.exports.empty(); });
        std::scoped_lock lock{m_mutex};
        const auto it = std::ranges::find_if(
            m_modules, [&](const auto& module) { return module->name == definition.name; });
        if (it != m_modules.end()) {
            **it = std::move(definition);
            return;
        }
        m_modules.push_back(std::make_unique<HleModuleDefinition>(std::move(definition)));
    }

    const HleModuleDefinition* FindModule(std::string_view name) const {
        constexpr std::string_view Extension = ".sprx";
        if (name.ends_with(Extension)) {
            name.remove_suffix(Extension.size());
        }
        std::scoped_lock lock{m_mutex};
        const auto find_exact = [&](std::string_view target) -> const HleModuleDefinition* {
            const auto it = std::ranges::find_if(m_modules, [&](const auto& module) {
                auto registered_name = std::string_view{module->name};
                if (registered_name.ends_with(Extension)) {
                    registered_name.remove_suffix(Extension.size());
                }
                return registered_name == target;
            });
            return it == m_modules.end() ? nullptr : it->get();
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
    std::vector<std::unique_ptr<HleModuleDefinition>> m_modules;
};

void InitHLELibs(HleModuleRegistry& hle_modules);
bool IsSystemModuleLleAllowed(std::string_view module_name);
const HleModuleDefinition* FindOrRegisterHleModule(HleModuleRegistry& hle_modules,
                                                   std::string_view module_name);

} // namespace Libraries
