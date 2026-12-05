// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/arch.h"
#include "common/elf_info.h"
#include "common/singleton.h"
#include "core/libraries/ajm/ajm.h"
#include "core/libraries/app_content/app_content.h"
#include "core/libraries/audio/audioin.h"
#include "core/libraries/audio/audioout.h"
#include "core/libraries/audio3d/audio3d.h"
#include "core/libraries/audio3d/audio3d_openal.h"
#include "core/libraries/avplayer/avplayer.h"
#include "core/libraries/camera/camera.h"
#include "core/libraries/companion/companion_httpd.h"
#include "core/libraries/companion/companion_util.h"
#include "core/libraries/composite/composite.h"
#include "core/libraries/content_export/content_export.h"
#include "core/libraries/disc_map/disc_map.h"
#include "core/libraries/fiber/fiber.h"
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
#include "core/libraries/keyboard/keyboard.h"
#include "core/libraries/libc_internal/libc_internal.h"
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
#include "emulator.h"

#include <array>

void LinkSymbolImpl(Core::Loader::SymbolsResolver* sym, char const* nid, char const* lib,
                    u16 libversion, char const* mod, u64 symbol,
                    Core::Loader::SymbolType sym_type) {
    Core::Loader::SymbolResolver sr{};
    sr.name = nid;
    sr.library = lib;
    sr.library_version = libversion;
    sr.module = mod;
    sr.type = sym_type;
    sym->AddSymbol(sr, symbol);
}

namespace Libraries {

static void RegisterAudio3d(Core::Loader::SymbolsResolver* sym) {
    if (EmulatorSettings.GetAudioBackend() == AudioBackend::OpenAL) {
        Libraries::Audio3dOpenAL::RegisterLib(sym);
    } else {
        Libraries::Audio3d::RegisterLib(sym);
    }
}

static std::filesystem::path GetGameSpecificModulesPath() {
    auto* game_info = Common::Singleton<Common::ElfInfo>::Instance();
    const auto& sys_module_path = EmulatorSettings.GetSysModulesDir();
    return sys_module_path / (game_info->GameSerial().empty() ? std::string_view("no_serial")
                                                              : game_info->GameSerial());
}

bool IsCompositeHleEnabled() {
    return !std::filesystem::exists(GetGameSpecificModulesPath() / "libSceComposite.sprx");
}

void InitHLELibs(Core::Loader::SymbolsResolver* sym) {
    LOG_INFO(Lib_Kernel, "Initializing HLE libraries");

    const auto game_specific_modules_path = GetGameSpecificModulesPath();
    {
        constexpr auto ModulesToLoad = std::to_array<Core::SysModules>({
            {"libkernel.sprx", Libraries::Kernel::RegisterLib},
            {"libSceGnmDriver.sprx", Libraries::GnmDriver::RegisterLib},
            {"libSceVideoOut.sprx", Libraries::VideoOut::RegisterLib},
            {"libSceComposite.sprx", Libraries::Composite::RegisterLib},
            {"libSceUserService.sprx", Libraries::UserService::RegisterLib},
            {"libSceSystemService.sprx", Libraries::SystemService::RegisterLib},
            {"libSceSysUtil.sprx", Libraries::SysUtil::RegisterLib},
            {"libScePad.sprx", Libraries::Pad::RegisterLib},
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
            {"libSceSsl2.sprx", Libraries::Ssl2::RegisterLib},
            {"libSceSysmodule.sprx", Libraries::SysModule::RegisterLib},
            {"libSceNpCommerce.sprx", Libraries::Np::NpCommerce::RegisterLib},
            {"libSceNpCommon.sprx", Libraries::Np::NpCommon::RegisterLib},
            {"libSceNpManager.sprx", Libraries::Np::NpManager::RegisterLib},
            {"libSceNpMatching2.sprx", Libraries::Np::NpMatching2::RegisterLib},
            {"libSceNpSignaling.sprx", Libraries::Np::NpSignaling::RegisterLib},
            {"libSceNpScore.sprx", Libraries::Np::NpScore::RegisterLib},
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
        });

        for (auto mod : ModulesToLoad) {
            if (mod.module_name == "libSceGnmDriver.sprx") {
                auto lle_file = Kernel::sceKernelIsNeoMode() ? "libSceGnmDriverForNeoMode.sprx"
                                                             : mod.module_name;
                if (std::filesystem::exists(game_specific_modules_path / lle_file)) {
                    LOG_WARNING(Loader, "{} LLEd", lle_file);
                } else {
                    mod.callback(sym);
                }
            } else if (std::filesystem::exists(game_specific_modules_path / mod.module_name)) {
                LOG_WARNING(Loader, "{} LLEd", mod.module_name);
            } else {
                mod.callback(sym);
            }
        }
    }
}

} // namespace Libraries
