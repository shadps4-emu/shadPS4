// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/arch.h"
#include "common/elf_info.h"
#include "common/singleton.h"
#include "core/emulator_settings.h"
#include "core/kernel/process.h"
#include "core/libraries/ajm/ajm.h"
#include "core/libraries/app_content/app_content.h"
#include "core/libraries/audio/audioin.h"
#include "core/libraries/audio/audioout.h"
#include "core/libraries/audio3d/audio3d.h"
#include "core/libraries/audio3d/audio3d_openal.h"
#include "core/libraries/audiodec/audiodec.h"
#include "core/libraries/avplayer/avplayer.h"
#include "core/libraries/avsetting/avsetting.h"
#include "core/libraries/camera/camera.h"
#include "core/libraries/companion/companion_httpd.h"
#include "core/libraries/companion/companion_util.h"
#include "core/libraries/composite/composite.h"
#include "core/libraries/content_export/content_export.h"
#include "core/libraries/disc_map/disc_map.h"
#include "core/libraries/fiber/fiber.h"
#include "core/libraries/font/font.h"
#include "core/libraries/font/fontft.h"
#include "core/libraries/fs_internal_for_vsh/fs_internal_for_vsh.h"
#include "core/libraries/game_custom_data_dialog/game_custom_data_dialog.h"
#include "core/libraries/game_live_streaming/gamelivestreaming.h"
#include "core/libraries/gnmdriver/gnmdriver.h"
#include "core/libraries/hmd/hmd.h"
#include "core/libraries/hmd/hmd_setup_dialog.h"
#include "core/libraries/hmd/vrservicedialog.h"
#include "core/libraries/ime/error_dialog.h"
#include "core/libraries/ime/ime.h"
#include "core/libraries/ime/ime_dialog.h"
#include "core/libraries/invitation_dialog/invitation_dialog.h"
#include "core/libraries/jpeg/jpegdec.h"
#include "core/libraries/jpeg/jpegenc.h"
#include "core/libraries/kernel/kernel.h"
#include "core/libraries/kernel/process.h"
#include "core/libraries/keyboard/keyboard.h"
#include "core/libraries/libc_internal/libc_internal.h"
#include "core/libraries/libpng/pngdec.h"
#include "core/libraries/libpng/pngenc.h"
#include "core/libraries/libs.h"
#include "core/libraries/mouse/mouse.h"
#include "core/libraries/move/move.h"
#include "core/libraries/music/music_player_service.h"
#include "core/libraries/net/net.h"
#include "core/libraries/network/http.h"
#include "core/libraries/network/http2.h"
#include "core/libraries/network/netctl.h"
#include "core/libraries/network/ssl.h"
#include "core/libraries/network/ssl2.h"
#include "core/libraries/ngs2/ngs2.h"
#include "core/libraries/np/np_auth/np_auth.h"
#include "core/libraries/np/np_commerce/np_commerce.h"
#include "core/libraries/np/np_common.h"
#include "core/libraries/np/np_entitlement_access.h"
#include "core/libraries/np/np_manager.h"
#include "core/libraries/np/np_matching2/np_matching2.h"
#include "core/libraries/np/np_partner.h"
#include "core/libraries/np/np_party.h"
#include "core/libraries/np/np_profile_dialog/np_profile_dialog.h"
#include "core/libraries/np/np_score/np_score.h"
#include "core/libraries/np/np_signaling/np_signaling.h"
#include "core/libraries/np/np_sns_facebook_dialog.h"
#include "core/libraries/np/np_trophy.h"
#include "core/libraries/np/np_tus/np_tus.h"
#include "core/libraries/np/np_utility/np_utility.h"
#include "core/libraries/np/np_web_api/np_web_api.h"
#include "core/libraries/np/np_web_api2/np_web_api2.h"
#include "core/libraries/pad/pad.h"
#include "core/libraries/playgo/playgo.h"
#include "core/libraries/playgo/playgo_dialog.h"
#include "core/libraries/random/random.h"
#include "core/libraries/razor_cpu/razor_cpu.h"
#include "core/libraries/remote_play/remoteplay.h"
#include "core/libraries/rtc/rtc.h"
#include "core/libraries/rudp/rudp.h"
#include "core/libraries/save_data/dialog/savedatadialog.h"
#include "core/libraries/save_data/savedata.h"
#include "core/libraries/screenshot/screenshot.h"
#include "core/libraries/share_play/shareplay.h"
#include "core/libraries/signin_dialog/signindialog.h"
#include "core/libraries/sysmodule/sysmodule.h"
#include "core/libraries/system/commondialog.h"
#include "core/libraries/system/msgdialog.h"
#include "core/libraries/system/systemservice.h"
#include "core/libraries/system/sysutil.h"
#include "core/libraries/system/userservice.h"
#include "core/libraries/system_gesture/system_gesture.h"
#include "core/libraries/ulobjmgr/ulobjmgr.h"
#include "core/libraries/usbd/usbd.h"
#include "core/libraries/usbd/usbstorage.h"
#include "core/libraries/video_recording/video_recording.h"
#include "core/libraries/videodec/vdeccore.h"
#include "core/libraries/videodec/vdecsw.h"
#include "core/libraries/videodec/videocore_server.h"
#include "core/libraries/videodec/videodec.h"
#include "core/libraries/videodec/videodec2.h"
#include "core/libraries/videoout/video_out.h"
#include "core/libraries/voice/voice.h"
#include "core/libraries/vr_tracker/vr_tracker.h"
#include "core/libraries/web_browser_dialog/webbrowserdialog.h"
#include "core/libraries/zlib/zlib_sce.h"

#include "core/libraries/kernel/time.h"

namespace Libraries {

static void RegisterAudio3d(HleModuleDefinition& module) {
    if (EmulatorSettings.GetAudioBackend() == AudioBackend::OpenAL) {
        Libraries::Audio3dOpenAL::RegisterLib(module);
    } else {
        Libraries::Audio3d::RegisterLib(module);
    }
}

static std::filesystem::path GetGameSpecificModulesPath() {
    const auto* proc = Core::TryCurProc();
    const std::string_view serial = (proc != nullptr && !proc->cusa_name.empty())
                                        ? std::string_view{proc->cusa_name}
                                        : Common::ElfInfo::Instance().GameSerial();
    const auto& sys_module_path = EmulatorSettings.GetSysModulesDir();
    return sys_module_path / (serial.empty() ? std::string_view("no_serial") : serial);
}

bool IsCompositeHleEnabled() {
    return !std::filesystem::exists(GetGameSpecificModulesPath() / "libSceComposite.sprx");
}

static constexpr HleSysModule HLE_LIBRARIES[] = {
    {"libkernel.sprx", Libraries::Kernel::RegisterLib},
    {"libSceDipsw.sprx", Libraries::Kernel::RegisterDipsw},
    {"libSceLibcInternal.sprx", Libraries::LibcInternal::RegisterLib},
    {"libSceGnmDriver.sprx", Libraries::GnmDriver::RegisterLib},
    {"libSceVideoOut.sprx", Libraries::VideoOut::RegisterLib},
    {"libSceAvSetting.sprx", Libraries::AvSetting::RegisterLib},
    {"libSceComposite.sprx", Libraries::Composite::RegisterLib},
    {"libSceUserService.sprx", Libraries::UserService::RegisterLib},
    {"libSceSystemService.sprx", Libraries::SystemService::RegisterLib},
    {"libScePad.sprx", Libraries::Pad::RegisterLib},
    {"libSceSysUtil.sprx", Libraries::SysUtil::RegisterLib},
    {"libSceCommonDialog.sprx", Libraries::CommonDialog::RegisterLib},
    {"libSceMsgDialog.sprx", Libraries::MsgDialog::RegisterLib},
    {"libSceAudioOut.sprx", Libraries::AudioOut::RegisterLib},
    {"libSceAudioIn.sprx", Libraries::AudioIn::RegisterLib},
    {"libSceAudio3d.sprx", RegisterAudio3d},
    {"libSceHttp.sprx", Libraries::Http::RegisterLib},
    {"libSceHttp2.sprx", Libraries::Http2::RegisterLib},
    {"libSceNet.sprx", Libraries::Net::RegisterLib},
    {"libSceNetCtl.sprx", Libraries::NetCtl::RegisterLib},
    {"libSceSaveData.sprx", Libraries::SaveData::RegisterLib},
    {"libSceSaveDataDialog.sprx", Libraries::SaveData::Dialog::RegisterLib},
    {"libSceSysmodule.sprx", Libraries::SysModule::RegisterLib},
    {"libSceNpCommerce.sprx", Libraries::Np::NpCommerce::RegisterLib},
    {"libSceNpCommon.sprx", Libraries::Np::NpCommon::RegisterLib},
    {"libSceNpManager.sprx", Libraries::Np::NpManager::RegisterLib},
    {"libSceNpMatching2.sprx", Libraries::Np::NpMatching2::RegisterLib},
    {"libSceNpSignaling.sprx", Libraries::Np::NpSignaling::RegisterLib},
    {"libSceNpScoreRanking.sprx", Libraries::Np::NpScore::RegisterLib},
    {"libSceNpTrophy.sprx", Libraries::Np::NpTrophy::RegisterLib},
    {"libSceNpWebApi.sprx", Libraries::Np::NpWebApi::RegisterLib},
    {"libSceNpWebApi2.sprx", Libraries::Np::NpWebApi2::RegisterLib},
    {"libSceNpProfileDialog.sprx", Libraries::Np::NpProfileDialog::RegisterLib},
    {"libSceNpSnsFacebookDialog.sprx", Libraries::Np::NpSnsFacebookDialog::RegisterLib},
    {"libSceNpAuth.sprx", Libraries::Np::NpAuth::RegisterLib},
    {"libSceNpEntitlementAccess.sprx", Libraries::Np::NpEntitlementAccess::RegisterLib},
    {"libSceNpParty.sprx", Libraries::Np::NpParty::RegisterLib},
    {"libSceNpPartner001.sprx", Libraries::Np::NpPartner::RegisterLib},
    {"libSceNpTus.sprx", Libraries::Np::NpTus::RegisterLib},
    {"libSceScreenShot.sprx", Libraries::ScreenShot::RegisterLib},
    {"libSceAppContent.sprx", Libraries::AppContent::RegisterLib},
    {"libScePlayGo.sprx", Libraries::PlayGo::RegisterLib},
    {"libScePlayGoDialog.sprx", Libraries::PlayGo::Dialog::RegisterLib},
    {"libSceRandom.sprx", Libraries::Random::RegisterLib},
    {"libSceUsbd.sprx", Libraries::Usbd::RegisterLib},
    {"libSceUsbStorage.sprx", Libraries::UsbStorage::RegisterLib},
    {"libSceMusicPlayerService.sprx", Libraries::MusicPlayerService::RegisterLib},
    {"libSceJpegDec.sprx", Libraries::JpegDec::RegisterLib},
    {"libSceAjm.sprx", Libraries::Ajm::RegisterLib},
    {"libSceErrorDialog.sprx", Libraries::ErrorDialog::RegisterLib},
    {"libSceImeDialog.sprx", Libraries::ImeDialog::RegisterLib},
    {"libSceVdecsw.sprx", Libraries::Vdecsw::RegisterLib},
    {"libSceVideodec.sprx", Libraries::Videodec::RegisterLib},
    {"libSceVideodec2.sprx", Libraries::Videodec2::RegisterLib},
    {"libSceVdecCore.sprx", Libraries::VdecCore::RegisterLib},
    {"libSceVideoCoreServerInterface.sprx", Libraries::VideoCoreServer::RegisterLib},
    {"libSceIme.sprx", Libraries::Ime::RegisterLib},
    {"libSceGameLiveStreaming.sprx", Libraries::GameLiveStreaming::RegisterLib},
    {"libSceSharePlay.sprx", Libraries::SharePlay::RegisterLib},
    {"libSceRemoteplay.sprx", Libraries::Remoteplay::RegisterLib},
    {"libSceRazorCpu.sprx", Libraries::RazorCpu::RegisterLib},
    {"libSceMove.sprx", Libraries::Move::RegisterLib},
    {"libSceMouse.sprx", Libraries::Mouse::RegisterLib},
    {"libSceKeyboard.sprx", Libraries::Keyboard::RegisterLib},
    {"libSceWebBrowserDialog.sprx", Libraries::WebBrowserDialog::RegisterLib},
    {"libSceZlib.sprx", Libraries::Zlib::RegisterLib},
    {"libSceHmd.sprx", Libraries::Hmd::RegisterLib},
    {"libSceHmdSetupDialog.sprx", Libraries::HmdSetupDialog::RegisterLib},
    {"libSceDiscMap.sprx", Libraries::DiscMap::RegisterLib},
    {"libSceFsInternalForVsh.sprx", Libraries::FsInternalForVsh::RegisterLib},
    {"ulobjmgr.sprx", Libraries::Ulobjmgr::RegisterLib},
    {"libSceSigninDialog.sprx", Libraries::SigninDialog::RegisterLib},
    {"libSceCamera.sprx", Libraries::Camera::RegisterLib},
    {"libSceCompanionHttpd.sprx", Libraries::CompanionHttpd::RegisterLib},
    {"libSceCompanionUtil.sprx", Libraries::CompanionUtil::RegisterLib},
    {"libSceVoice.sprx", Libraries::Voice::RegisterLib},
    {"libSceVrTracker.sprx", Libraries::VrTracker::RegisterLib},
    {"libSceVrTrackerDialog.sprx", Libraries::VrServiceDialog::RegisterLib},
    {"libSceContentExport.sprx", Libraries::ContentExport::RegisterLib},
    {"libSceVideoRecording.sprx", Libraries::VideoRecording::RegisterLib},
    {"libSceInvitationDialog.sprx", Libraries::InvitationDialog::RegisterLib},
    {"libSceGameCustomDataDialog.sprx", Libraries::GameCustomDataDialog::RegisterLib},
    {"libSceNpUtility.sprx", Libraries::Np::NpUtility::RegisterLib},
#ifdef ARCH_X86_64
    {"libSceFiber.sprx", Libraries::Fiber::RegisterLib},
#endif
    // Loading libSceSsl is locked behind a title workaround that currently applies to
    // nothing.
    // {"libSceSsl.sprx", Libraries::Ssl::RegisterLib},
};

static constexpr HleSysModule ALLOWED_LLE_MODULES[] = {
    {"libSceNgs2.sprx", &Libraries::Ngs2::RegisterLib},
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
    {"libSceShellUIUtil.sprx", nullptr},
    {"libSceSysCore.sprx", &Libraries::Kernel::RegisterSysCore},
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
    {"libSceGLSlimServerVSH.sprx", nullptr},
    {"libSceAppInstUtil.sprx", nullptr},
    {"libSceBgft.sprx", nullptr},
    {"libSceNKWeb.sprx", nullptr},
    {"libSceNKWebKit.sprx", nullptr},
    {"libSceNKWebKitRequirements.sprx", nullptr},
    {"libSceWeb.sprx", nullptr},
    {"libSceWebKit2.sprx", nullptr},
    {"libSceWebKit2Secure.sprx", nullptr},
    {"libScePosixForWebKit.sprx", nullptr},
    {"libSceJitBridge.sprx", nullptr},
    {"libSceJsc.sprx", nullptr},
    {"libSceJscCompiler.sprx", nullptr},
    {"libSceOrbisCompat.sprx", nullptr},
    {"libSceManxWtf.sprx", nullptr},
    {"libSceVnaInternal.sprx", nullptr},
    {"libSceVnaWebsocket.sprx", nullptr},
    {"libSceSsl2.sprx", &Libraries::Ssl2::RegisterLib},
    {"libSceLibreSsl.sprx", nullptr},
    {"libSceLibreSsl3.sprx", nullptr},
    {"libcurl.sprx", nullptr},
    {"libicu.sprx", nullptr},
    {"libcairo.sprx", nullptr},
    {"libScePsmUtil.sprx", nullptr},
    {"libmono-btls-shared.sprx", nullptr},
    {"libmonosgen-2.0.sprx", nullptr},
    {"libmono-profiler-log.sprx", nullptr},
};

template <size_t N>
static const HleSysModule* FindSysModuleByName(const HleSysModule (&table)[N],
                                               std::string_view module_name) {
    auto normalize = [](std::string_view name) -> std::string_view {
        for (const std::string_view ext : {".sprx", ".prx"}) {
            if (name.ends_with(ext)) {
                name.remove_suffix(ext.size());
                break;
            }
        }
        return name;
    };
    const std::string_view req_stem = normalize(module_name);
    auto match = [&](std::string_view target_stem) -> const HleSysModule* {
        const auto it = std::ranges::find_if(table, [&](const HleSysModule& module) {
            return normalize(module.module_name) == target_stem;
        });
        return it == std::end(table) ? nullptr : it;
    };
    if (const auto* exact = match(req_stem)) {
        return exact;
    }
    for (const std::string_view suffix : {"ForNeoMode", "ForNeo", "_padebug", "_debug"}) {
        if (req_stem.ends_with(suffix)) {
            if (const auto* base = match(req_stem.substr(0, req_stem.size() - suffix.size()))) {
                return base;
            }
        }
    }
    return nullptr;
}

bool IsHleLibraryModule(std::string_view module_name) {
    return FindSysModuleByName(HLE_LIBRARIES, module_name) != nullptr;
}

bool IsSystemModuleLleAllowed(std::string_view module_name) {
    return FindSysModuleByName(ALLOWED_LLE_MODULES, module_name) != nullptr;
}

const HleModuleDefinition* FindOrRegisterHleModule(HleModuleRegistry& hle_modules,
                                                   std::string_view module_name) {
    if (const auto* definition = hle_modules.FindModule(module_name)) {
        return definition;
    }
    if (const auto* lle_entry = FindSysModuleByName(ALLOWED_LLE_MODULES, module_name);
        lle_entry && lle_entry->callback) {
        auto name = lle_entry->module_name;
        if (name.ends_with(".sprx")) {
            name.remove_suffix(5);
        }
        return &hle_modules.RegisterModule(name, lle_entry->callback);
    }
    return nullptr;
}

void InitHLELibs(HleModuleRegistry& hle_modules) {
    Core::InitializeGuestClock();
    LOG_INFO(Lib_Kernel, "Initializing HLE libraries");

    const auto game_specific_modules_path = GetGameSpecificModulesPath();
    auto& primary_hle = Core::PrimaryProc().hle_modules;
    if (&hle_modules != &primary_hle && !primary_hle.IsEmpty()) {
        hle_modules.CopyFrom(primary_hle, [&](std::string_view module_name) {
            std::string filename{module_name};
            filename += ".sprx";
            if (std::filesystem::exists(game_specific_modules_path / filename)) {
                LOG_WARNING(Loader, "{} LLEd", filename);
                return false;
            }
            return true;
        });
        return;
    }

    for (const auto& lib : HLE_LIBRARIES) {
        auto filename = lib.module_name;
        if (filename == "libSceGnmDriver.sprx" && Core::IsGuestNeoMode()) {
            filename = "libSceGnmDriverForNeoMode.sprx";
        }
        if (std::filesystem::exists(game_specific_modules_path / filename)) {
            LOG_WARNING(Loader, "{} LLEd", filename);
            if (filename == "libkernel.sprx") {
                Libraries::Kernel::InitKernelRuntime();
            }
            continue;
        }
        if (filename.ends_with(".sprx")) {
            filename.remove_suffix(5);
        }
        hle_modules.RegisterModule(filename, lib.callback);
    }
}

} // namespace Libraries
