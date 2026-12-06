// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/assert.h"
#include "common/elf_info.h"
#include "common/logging/log.h"
#include "core/emulator_settings.h"
#include "core/file_sys/fs.h"
#include "core/libraries/audiodec/audiodec.h"
#include "core/libraries/avplayer/avplayer.h"
#include "core/libraries/disc_map/disc_map.h"
#include "core/libraries/font/font.h"
#include "core/libraries/font/fontft.h"
#include "core/libraries/jpeg/jpegdec.h"
#include "core/libraries/jpeg/jpegenc.h"
#include "core/libraries/kernel/kernel.h"
#include "core/libraries/kernel/orbis_error.h"
#include "core/libraries/libc_internal/libc_internal.h"
#include "core/libraries/libpng/pngdec.h"
#include "core/libraries/libpng/pngenc.h"
#include "core/libraries/libs.h"
#include "core/libraries/ngs2/ngs2.h"
#include "core/libraries/rtc/rtc.h"
#include "core/libraries/rudp/rudp.h"
#include "core/libraries/sysmodule/sysmodule_error.h"
#include "core/libraries/sysmodule/sysmodule_internal.h"
#include "core/libraries/sysmodule/sysmodule_table.h"
#include "core/libraries/system_gesture/system_gesture.h"
#include "core/memory/dynlib.h"
#include "core/memory/kernel.h"
#include "emulator.h"

namespace Libraries::SysModule {

namespace {

Core::SysmoduleState GetSysmoduleState(Core::Proc& proc, u32 index) {
    std::scoped_lock lk{proc.sysmodules_mutex};
    const auto it = proc.sysmodules.find(index);
    return it != proc.sysmodules.end() ? it->second : Core::SysmoduleState{};
}

void UpdateSysmoduleState(Core::Proc& proc, u32 index, s32 delta, std::optional<s32> handle) {
    std::scoped_lock lk{proc.sysmodules_mutex};
    auto& state = proc.sysmodules[index];
    state.is_loaded = std::max(0, state.is_loaded + delta);
    if (handle.has_value()) {
        state.handle = *handle;
    }
}

s32 AllocStubHandle(Core::Proc& proc) {
    std::scoped_lock lk{proc.sysmodules_mutex};
    return proc.next_sysmodule_stub_handle++;
}

} // namespace

bool g_need_scelibc = false, g_need_fios2 = false;

s32 getModuleHandle(s32 id, s32* handle) {
    if (id == 0) {
        return ORBIS_SYSMODULE_ERROR_INVALID_VALUE;
    }
    auto& proc = Core::CurProc();
    for (u32 i = 0; i < g_num_modules; i++) {
        const OrbisSysmoduleModuleInternal& mod = g_modules_array[i];
        if (mod.id != id) {
            continue;
        }
        const auto state = GetSysmoduleState(proc, i);
        if (state.is_loaded < 1) {
            return ORBIS_SYSMODULE_ERROR_UNLOADED;
        }
        if (handle != nullptr) {
            *handle = state.handle;
        }
        return ORBIS_OK;
    }
    return ORBIS_SYSMODULE_ERROR_INVALID_VALUE;
}

bool isCalledFromSysModule(VAddr addr) {
    auto& proc = Core::CurProc();
    auto& dl = proc.p_dynlib;
    for (u32 i = 0; i < g_num_modules; i++) {
        const auto state = GetSysmoduleState(proc, i);
        if (state.is_loaded <= 0 || state.handle <= 0) {
            continue;
        }
        const auto* loaded = dl.FindObjByHandle(state.handle);
        if (loaded &&
            (loaded->ContainsSegmentAddress(addr, 1) || loaded->ContainsSegmentAddress(addr, 2))) {
            return true;
        }
    }
    if (const auto* loaded = dl.GetLibByAddr(addr);
        loaded && loaded->IsSystemLib() &&
        (loaded->ContainsSegmentAddress(addr, 1) || loaded->ContainsSegmentAddress(addr, 2))) {
        return true;
    }
    return false;
}

bool shouldHideName(const char* module_name) {
    for (u64 i = 0; i < g_num_modules; i++) {
        OrbisSysmoduleModuleInternal mod = g_modules_array[i];
        if ((mod.flags & OrbisSysmoduleModuleInternalFlags::IsGame) == 0) {
            continue;
        }
        u64 name_length = std::strlen(mod.name);
        char name_copy[0x100];
        std::strncpy(name_copy, mod.name, sizeof(name_copy));
        // Module table stores names without extensions, so check with .prx appended to the name.
        std::strncpy(&name_copy[name_length], ".prx", 4);
        s32 result = std::strncmp(module_name, name_copy, sizeof(name_copy));
        if (result == 0) {
            return true;
        }

        // libSceFios2 and libc are checked as both sprx or prx modules.
        if (i == 3) {
            result = std::strncmp(module_name, "libSceFios2.sprx", sizeof(name_copy));
        } else if (i == 4) {
            result = std::strncmp(module_name, "libc.sprx", sizeof(name_copy));
        }

        if (result == 0) {
            return true;
        }
    }
    return false;
}

bool isDebugModule(s32 id) {
    for (OrbisSysmoduleModuleInternal mod : g_modules_array) {
        if (mod.id == id && (mod.flags & OrbisSysmoduleModuleInternalFlags::IsDebug) != 0) {
            return true;
        }
    }
    return false;
}

u32 validateModuleId(s32 id) {
    if ((id & 0x7fffffff) == 0) {
        return ORBIS_SYSMODULE_ERROR_INVALID_VALUE;
    }

    s32 sdk_ver = 0;
    ASSERT_MSG(!Kernel::sceKernelGetCompiledSdkVersion(&sdk_ver),
               "Failed to retrieve compiled SDK version");

    // libSceGameCustomDialog isn't loadable on SDK >= 7.50
    if (id == 0xb8 && sdk_ver >= Common::ElfInfo::FW_750) {
        return ORBIS_SYSMODULE_ERROR_INVALID_VALUE;
    }

    // libSceNpSnsFacebookDialog isn't loadable on SDK >= 7.00
    if (id == 0xb0 && sdk_ver >= Common::ElfInfo::FW_700) {
        return ORBIS_SYSMODULE_ERROR_INVALID_VALUE;
    }

    // libSceJson isn't loadable on SDK >= 3.00
    if (id == 0x80 && sdk_ver >= Common::ElfInfo::FW_300) {
        return ORBIS_SYSMODULE_ERROR_INVALID_VALUE;
    }

    // Cannot load debug modules on retail hardware.
    if (isDebugModule(id) && !EmulatorSettings.IsDevKit()) {
        return ORBIS_SYSMODULE_ERROR_INVALID_VALUE;
    }

    return ORBIS_OK;
}

s32 loadModuleInternal(s32 index, s32 argc, const void* argv, s32* res_out) {
    auto& proc = Core::CurProc();
    auto& dl = proc.p_dynlib;
    auto* game_info = Common::Singleton<Common::ElfInfo>::Instance();

    // If the module is already loaded, increment is_loaded and return ORBIS_OK.
    const OrbisSysmoduleModuleInternal& mod = g_modules_array[index];
    if (GetSysmoduleState(proc, index).is_loaded > 0) {
        UpdateSysmoduleState(proc, index, 1, std::nullopt);
        return ORBIS_OK;
    }

    s32 start_result = 0;
    // Most of the logic the actual module has here is to get the correct location of this module.
    // Since we only care about a small subset of LLEs, we can simplify this logic.
    if ((mod.flags & OrbisSysmoduleModuleInternalFlags::IsGame) != 0) {
        std::string guest_path = std::string("/app0/sce_module/").append(mod.name);
        guest_path.append(".prx");
        s32 result = dl.LoadStartModule(guest_path, argc, argv, &start_result, nullptr, true);
        // If the module is missing, the library prints a very helpful message for developers.
        // We'll just log an error.
        if (result < 0) {
            LOG_ERROR(Lib_SysModule, "Failed to load game library {}", guest_path);
            return result;
        } else {
            // On success, the library validates module params and the module SDK version.
            // We don't store the information this uses, so skip the proper checks.
            UpdateSysmoduleState(proc, index, 1, result);
        }
    } else {
        // This is not a game library. We'll need to perform some checks,
        // but we don't need to perform the path resolution logic the actual library has.
        std::string mod_name = std::string(mod.name);

        // libSceGnmDriver case
        if (index == 0xd && EmulatorSettings.IsDevKit()) {
            // There are some other checks involved here that I am not familiar with.
            // Since we're not exactly running libSceGnmDriver LLE, this shouldn't matter too much.
            mod_name.append("_padebug");
        }

        // libSceSsl2 case
        if (index == 0x27 && false /*needs legacy ssl*/) {
            // Replaces module name with libSceSsl (index 0x15)
            mod_name.clear();
            mod_name.append(g_modules_array[0x15].name);
        }

        // libSceVrTracker case
        if (index == 0xb3 && EmulatorSettings.IsDevKit()) {
            mod_name.append("_debug");
        }

        if ((mod.flags & OrbisSysmoduleModuleInternalFlags::IsNeo) == 0 &&
            (mod.flags & OrbisSysmoduleModuleInternalFlags::IsNeoMode) != 0 &&
            Kernel::sceKernelIsNeoMode() == 1) {
            // PS4 Pro running in enhanced mode
            mod_name.append("ForNeoMode");
        } else if ((mod.flags & OrbisSysmoduleModuleInternalFlags::IsNeo) != 0 &&
                   EmulatorSettings.IsNeo()) {
            // PS4 Pro running in base mode
            mod_name.append("ForNeo");
        }

        // Append .sprx extension.
        mod_name.append(".sprx");

        // Now we need to check if the requested library is allowed to LLE.
        // First, we allow all modules from game-specific sys_modules
        const auto& sys_module_path = EmulatorSettings.GetSysModulesDir();
        if (!game_info->GameSerial().empty()) {
            const auto& game_specific_module_path =
                sys_module_path / game_info->GameSerial() / mod_name;
            if (std::filesystem::exists(game_specific_module_path)) {
                // The requested module is present in the game-specific sys_modules, load it.
                LOG_INFO(Loader, "Loading {} from game serial file {}", mod_name,
                         game_info->GameSerial());
                s32 handle =
                    dl.LoadStartModule(game_specific_module_path, argc, argv, &start_result);
                ASSERT_MSG(handle >= 0, "Failed to load module {}", mod_name);
                UpdateSysmoduleState(proc, index, 1, handle);
                if (res_out != nullptr) {
                    *res_out = start_result;
                }
                return ORBIS_OK;
            }
        }

        // We need to check a few things here.
        // First, check if this is a module we allow LLE for.
        constexpr auto ModulesToLoad = std::to_array<Core::SysModules>(
            {{"libSceNgs2.sprx", &Libraries::Ngs2::RegisterLib},
             {"libSceUlt.sprx", nullptr},
             {"libSceAvPlayer.sprx", &Libraries::AvPlayer::RegisterLib},
             {"libSceAvPlayerStreaming.sprx", nullptr},
             {"libSceRtc.sprx", &Libraries::Rtc::RegisterLib},
             {"libSceJpegDec.sprx", &Libraries::JpegDec::RegisterLib},
             {"libSceJpegEnc.sprx", &Libraries::JpegEnc::RegisterLib},
             {"libScePngDec.sprx", &Libraries::PngDec::RegisterLib},
             {"libScePngEnc.sprx", &Libraries::PngEnc::RegisterLib},
             {"libSceJson.sprx", nullptr},
             {"libSceJson2.sprx", nullptr},
             {"libSceCesCs.sprx", nullptr},
             {"libSceAt9Enc.sprx", nullptr},
             {"libSceAudiodec.sprx", &Libraries::Audiodec::RegisterLib},
             {"libSceAudiodecCpu.sprx", nullptr},
             {"libSceAudiodecCpuDdp.sprx", nullptr},
             {"libSceAudiodecCpuM4aac.sprx", nullptr},
             {"libSceAudiodecCpuDtsHdLbr.sprx", nullptr},
             {"libSceAudiodecCpuHevag.sprx", nullptr},
             {"libSceFont.sprx", &Libraries::Font::RegisterLib},
             {"libSceFontFt.sprx", &Libraries::FontFt::RegisterLib},
             {"libSceFreeTypeOt.sprx", nullptr},
             {"libSceFreeTypeOl.sprx", nullptr},
             {"libSceFreeTypeOptOl.sprx", nullptr},
             {"libSceBeisobmf.sprx", nullptr},
             {"libSceBemp2sys.sprx", nullptr},
             {"libSceVideoNativeExtEssential.sprx", nullptr},
             {"libSceRudp.sprx", &Libraries::Rudp::RegisterLib},
             {"libSceWkFontConfig.sprx", nullptr},
             {"libScePsmKitSystem.sprx", nullptr},
             {"libSceDepth.sprx", nullptr},
             {"libScePadTracker.sprx", nullptr},
             {"libSceMoveTracker.sprx", nullptr},
             {"libSceSystemGesture.sprx", &Libraries::SystemGesture::RegisterLib},
             {"libSceXml.sprx", nullptr},
             {"libSceIpmi.sprx", nullptr},
             {"libSceMbus.sprx", nullptr},
             {"libSceRegMgr.sprx", nullptr},
             {"libScePsm.sprx", nullptr},
             {"libSceSysCore.sprx", nullptr},
             {"libSceGifParser.sprx", nullptr},
             {"libScePngParser.sprx", nullptr},
             {"libSceJpegParser.sprx", nullptr},
             {"libSceGvMp4Parser.sprx", nullptr},
             {"libSceCdlgUtilServer.sprx", nullptr},
             {"libSceAbstractStorage.sprx", nullptr},
             {"libSceAbstractLocal.sprx", nullptr},
             {"libSceAbstractFacebook.sprx", nullptr},
             {"libSceAbstractYoutube.sprx", nullptr},
             {"libSceAbstractTwitter.sprx", nullptr},
             {"libSceAbstractDailymotion.sprx", nullptr},
             {"libSceImageUtil.sprx", nullptr},
             {"libSceVisionManager.sprx", nullptr},
             {"libSceMetadataReaderWriter.sprx", nullptr},
             {"libSceAsyncStorageInternal.sprx", nullptr},
             {"libScePigletv2VSH.sprx", nullptr},
             {"libSceGLSlimClientVSH.sprx", nullptr},
             {"libSceAppInstUtil.sprx", nullptr},
             {"libSceBgft.sprx", nullptr},
             {"libSceNKWeb.sprx", nullptr}});

        // Iterate through the allowed array
        const auto it = std::ranges::find_if(
            ModulesToLoad, [&](Core::SysModules module) { return mod_name == module.module_name; });
        const bool is_system_lle =
            proc.process_type == Kernel::ORBIS_KERNEL_PROCESS_TYPE_SYSTEM &&
            (mod_name == "libSceNpCommon.sprx" || mod_name == "libSceNpManager.sprx" ||
             mod_name == "libSceUserService.sprx" || mod_name == "libSceLoginMgrServer.sprx");
        if (it == ModulesToLoad.end() && !is_system_lle) {
            // Not an allowed LLE, stub success without warning.
            // Some internal checks rely on a handle, stub a valid one.
            UpdateSysmoduleState(proc, index, 1, AllocStubHandle(proc));
            if (res_out != nullptr) {
                *res_out = ORBIS_OK;
            }
            return ORBIS_OK;
        }

        // Allowed module, check if it exists
        const auto& module_path = sys_module_path / mod_name;
        s32 handle = -1;
        if (std::filesystem::exists(module_path)) {
            LOG_INFO(Loader, "Loading {}", mod_name);
            handle = dl.LoadStartModule(module_path, argc, argv, &start_result);
            ASSERT_MSG(handle >= 0, "Failed to load module {}", mod_name);
        } else if (it != ModulesToLoad.end()) {
            // Allowed LLE that isn't present, log message
            auto& [name, init_func] = *it;
            if (init_func) {
                LOG_INFO(Loader, "Can't Load {} switching to HLE", mod_name);
                init_func(&dl.hle_symbols);

                // When loading HLEs, we need to relocate imports
                // This ensures later module loads can see our HLE functions.
                dl.LoadRelocate();
            } else {
                LOG_INFO(Loader, "No HLE available for {} module", mod_name);
            }
            handle = AllocStubHandle(proc);
        }

        // Mark module as loaded.
        UpdateSysmoduleState(proc, index, 1, handle);
    }

    // Only successful loads will reach here
    if (res_out != nullptr) {
        *res_out = start_result;
    }

    return ORBIS_OK;
}

s32 loadModule(s32 id, s32 argc, const void* argv, s32* res_out) {
    // Retrieve the module to load from the table
    OrbisSysmoduleModuleInternal requested_module{};
    for (OrbisSysmoduleModuleInternal mod : g_modules_array) {
        if (mod.id == id) {
            requested_module = mod;
            break;
        }
    }
    if (requested_module.id != id || requested_module.id == 0) {
        return ORBIS_SYSMODULE_ERROR_INVALID_VALUE;
    }

    // Every module has a pointer to an array of indexes to modules that need loading.
    if (requested_module.to_load == nullptr) {
        return ORBIS_SYSMODULE_ERROR_FATAL;
    }

    LOG_INFO(Lib_SysModule, "Loading {}", requested_module.name);

    // Loop through every module that requires loading, in reverse order
    for (s64 i = requested_module.num_to_load - 1; i >= 0; i--) {
        // Modules flagged as debug modules only load for devkits
        u32 mod_index = requested_module.to_load[i];
        if ((!EmulatorSettings.IsDevKit() &&
             g_modules_array[mod_index].flags & OrbisSysmoduleModuleInternalFlags::IsDebug) != 0) {
            continue;
        }

        // Arguments and result should only be applied to the requested module
        // Dependencies don't receive these values.
        s32 result = 0;
        if (i != 0) {
            result = loadModuleInternal(mod_index, 0, nullptr, nullptr);
        } else {
            result = loadModuleInternal(mod_index, argc, argv, res_out);
        }

        // If loading any module fails, abort there.
        if (result != ORBIS_OK) {
            return result;
        }
    }
    return ORBIS_OK;
}

s32 loadModuleByNameInternal(const char* module_name, u64 args, const void* argp, u32 flags,
                             s32* pRes) {
    if (std::string_view(module_name) == "libSceComposite" && Libraries::IsCompositeHleEnabled()) {
        if (pRes != nullptr) {
            *pRes = ORBIS_OK;
        }
        return AllocStubHandle(Core::CurProc());
    }

    auto* mnt = Common::Singleton<Core::FileSys::MntPoints>::Instance();
    const char* sandbox_word = Kernel::sceKernelGetFsSandboxRandomWord();
    const bool has_sandbox = sandbox_word != nullptr && sandbox_word[0] != '\0';

    std::vector<std::string> candidates;
    candidates.reserve(8);
    for (const std::string_view ext : {".sprx", ".prx"}) {
        if (has_sandbox) {
            candidates.push_back(fmt::format("/{}/priv/lib/{}{}", sandbox_word, module_name, ext));
            candidates.push_back(
                fmt::format("/{}/common/lib/{}{}", sandbox_word, module_name, ext));
        }
        candidates.push_back(fmt::format("/system/priv/lib/{}{}", module_name, ext));
        candidates.push_back(fmt::format("/system/common/lib/{}{}", module_name, ext));
    }

    const auto load_sysmodule_path = [&](const std::string& path) -> s32 {
        s32 err = ORBIS_OK;
        const s32 handle =
            Core::CurProc().p_dynlib.LoadStartModule(path, args, argp, pRes, &err, true, flags);
        return handle != -1 ? handle : err;
    };

    const auto& sys_dir = EmulatorSettings.GetSysModulesDir();
    for (size_t i = 0; i + 1 < candidates.size(); ++i) {
        const std::string& path = candidates[i];
        const bool exists =
            (mnt && mnt->Exists(path)) ||
            std::filesystem::exists(sys_dir / std::filesystem::path(path).filename());
        if (!exists) {
            continue;
        }
        const s32 handle = load_sysmodule_path(path);
        if (handle > 0) {
            return handle;
        }
    }
    return load_sysmodule_path(candidates.back());
}

s32 unloadModule(s32 id, s32 argc, const void* argv, s32* res_out, bool is_internal) {
    auto& proc = Core::CurProc();
    OrbisSysmoduleModuleInternal mod{};
    for (s32 i = 0; i < g_modules_array.size(); i++) {
        mod = g_modules_array[i];
        if (mod.id != id) {
            continue;
        }

        // Skips checking libSceDiscMap
        if (i == 0x22) {
            continue;
        }

        // If the module is loaded once, and is part of the second preload list,
        // then return OK and do nothing.
        const auto state = GetSysmoduleState(proc, i);
        for (s32 index : g_preload_list_2) {
            if (index == i && state.is_loaded == 1) {
                return ORBIS_OK;
            }
        }

        // Found the correct module.
        break;
    }

    // If we failed to locate the module, return invalid id.
    if (mod.id != id || mod.id == 0) {
        return ORBIS_SYSMODULE_ERROR_INVALID_VALUE;
    }

    // If the module has no dependencies, then return an internal error.
    if (mod.num_to_load == 0 || mod.to_load == nullptr) {
        return ORBIS_SYSMODULE_ERROR_FATAL;
    }

    // Unload the module and it's dependencies
    auto& dl = proc.p_dynlib;
    for (s64 i = 0; i < mod.num_to_load; i++) {
        const u16 dep_index = mod.to_load[i];
        const OrbisSysmoduleModuleInternal& dep_mod = g_modules_array[dep_index];
        // If this is a debug module and we're not emulating a devkit, skip it.
        if ((dep_mod.flags & OrbisSysmoduleModuleInternalFlags::IsDebug) != 0 &&
            !EmulatorSettings.IsDevKit()) {
            continue;
        }

        // If the module to unload is marked as unloaded, then return not loaded
        const auto dep_state = GetSysmoduleState(proc, dep_index);
        if (dep_state.is_loaded == 0) {
            return ORBIS_SYSMODULE_ERROR_UNLOADED;
        }

        // By this point, all necessary checks are performed, decrement the load count.
        const s32 remaining = dep_state.is_loaded - 1;
        if (remaining == 0 && dep_state.handle > 0 &&
            dl.FindObjByHandle(dep_state.handle) != nullptr) {
            Kernel::sceKernelStopUnloadModule(dep_state.handle, i == 0 ? argc : 0,
                                              i == 0 ? argv : nullptr, 0, nullptr,
                                              i == 0 ? res_out : nullptr);
            UpdateSysmoduleState(proc, dep_index, -1, -1);
        } else {
            UpdateSysmoduleState(proc, dep_index, -1, std::nullopt);
            if (i == 0 && res_out != nullptr) {
                *res_out = ORBIS_OK;
            }
        }
    }
    return ORBIS_OK;
}

s32 preloadModulesForLibkernel() {
    // For now, default to loading g_preload_list_3.
    // As far as I can tell, g_preload_list_1 seems to be some sort of list with libs
    // that games don't typically use, and g_preload_list_2 is just a reorganized version of 3.
    s32 sdk_ver = 0;
    ASSERT_MSG(Kernel::sceKernelGetCompiledSdkVersion(&sdk_ver) == 0,
               "Failed to get compiled SDK version");
    for (u32 module_index : g_preload_list_3) {
        // As per usual, these are arrays of indexes for g_modules_array
        // libSceDbg, libScePerf, libSceMat, and libSceRazorCpu_debug.
        // These are skipped unless this console is a devkit.
        if ((module_index == 0x12 || module_index == 0x1e || module_index == 0x24 ||
             module_index == 0x26) &&
            !EmulatorSettings.IsDevKit()) {
            continue;
        }

        // libSceDiscMap case, skipped on newer SDK versions.
        if (module_index == 0x22 && sdk_ver >= Common::ElfInfo::FW_200) {
            continue;
        }

        // libSceDbgAssist is skipped on non-testkit consoles.
        // For now, stub check to non-devkit.
        if (module_index == 0x23 && !EmulatorSettings.IsDevKit()) {
            continue;
        }

        // libSceRazorCpu, skipped for old non-devkit consoles.
        if (module_index == 0x25 && sdk_ver < Common::ElfInfo::FW_450 &&
            !EmulatorSettings.IsDevKit()) {
            continue;
        }

        // libSceHttp2, skipped for SDK versions below 7.00.
        if (module_index == 0x28 && sdk_ver < Common::ElfInfo::FW_700) {
            continue;
        }

        // libSceNpWebApi2 and libSceNpGameIntent, skipped for SDK versions below 7.50
        if ((module_index == 0x29 || module_index == 0x2a) && sdk_ver < Common::ElfInfo::FW_750) {
            continue;
        }

        if (module_index == 1 || module_index == 2) {
            // libkernel and libSceLibcInternal aren't directly loaded here.
            // All we do for those is increment is_loaded
            UpdateSysmoduleState(Core::CurProc(), module_index, 1, std::nullopt);
            continue;
        }

        // Load the actual module
        s32 result = loadModuleInternal(module_index, 0, nullptr, nullptr);
        if (result != ORBIS_OK) {
            // On real hardware, module preloading must succeed or the game will abort.
            // To enable users to test homebrew easier, we'll log a critical error instead.
            if (g_modules_array[module_index].name == std::string("libc")) {
                ASSERT_MSG(!g_need_scelibc,
                           "libc.prx cannot be loaded, but the guest attempted to use it. "
                           "This usually indicates a corrupted dump.");
            } else if (g_modules_array[module_index].name == std::string("libSceFios2")) {
                ASSERT_MSG(!g_need_fios2,
                           "libSceFios2.prx cannot be loaded, but the guest attempted to use it. "
                           "This usually indicates a corrupted dump.");
            } else {
                LOG_CRITICAL(Lib_SysModule, "Failed to preload {}, expect crashes",
                             g_modules_array[module_index].name);
            }
        }
    }
    return ORBIS_OK;
}

} // namespace Libraries::SysModule
