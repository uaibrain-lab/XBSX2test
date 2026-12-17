// SPDX-License-Identifier: GPL-3.0-or-later
// UaiBrain Xbox: PCSX2 embedded in the SAME AppContainer as the Hub XAML shell.
// This file deliberately does not register an Application, CoreApplication::Run,
// a URI handler, or another APPX. It uses the existing XBSX2 CPU thread.
#include "pcsx2/PrecompiledHeader.h"
// Export declaration lives in the shared C ABI header (MSVC C2375 fix).
#define UAIBRAIN_PS2_CORE_PROVIDER_BUILD 1
#include "ps2_embedded_core_v2.h"
#include "UWPHost.h"
#include "HubSharedHome.h"
#include "pcsx2/VMManager.h"
#include "pcsx2/AraraAchievementMemory.h"
#include "pcsx2/Host/AudioStream.h"
#include "pcsx2/USB/USB.h"
#include "pcsx2/USB/deviceproxy.h"
#include "common/Console.h"
#include "common/StringUtil.h"
#include "common/Timer.h"
#include <cstring>
#include "pcsx2/Achievements.h"
#include "pcsx2/CDVD/CDVDcommon.h"
#include "pcsx2/CDVD/IsoFileFormats.h"
#include "Ps2DiscIdentity.h"
#include "pcsx2/ImGui/ImGuiManager.h"
#include "pcsx2/MTGS.h"
#include "pcsx2/SaveState.h"
#include "pcsx2/GS/GS.h"
#include "pcsx2/SIO/Sio.h"
#include "pcsx2/SIO/Memcard/MemoryCardFile.h"
#include "common/SettingsInterface.h"
#include <algorithm>
#include <array>
#include <cmath>
#include "common/Error.h"
#include "common/FileSystem.h"
#include <windows.h>
#include <fileapifromapp.h>
#include <winioctl.h>
#include <winrt/Windows.UI.Core.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Storage.h>
// Embedded DLL has no SDL_main entrypoint. Match the standalone UWP host:
// prevent SDL3 from rewriting the app entrypoint, then initialize SDL manually.
#define SDL_MAIN_HANDLED
#include <SDL3/SDL_main.h>
#include <atomic>
#include <string>
#include <memory>
#include <mutex>
#include <string_view>
#include <thread>

namespace {
std::atomic<bool> s_attached{false};
std::atomic<bool> s_boot_queued{false};
std::atomic<bool> s_exit_after_boot{false};
std::atomic<bool> s_save_on_exit{true};
std::atomic<int> s_menu_result{UAIBRAIN_PS2_MENU_IDLE};
// CPU thread publishes only acknowledged changes.
std::atomic<int> s_menu_adjusted_value{-1};
// What the host's menu shows. Written by the CPU thread, read by the host's.
struct MenuPicture { u32 width=0,height=0; std::vector<u32> pixels; };
struct MenuState { bool used=false; s64 modified=0; MenuPicture picture; };
std::mutex s_menu_data_mutex;
std::vector<int> s_menu_values;
std::vector<std::string> s_menu_details;
std::string s_menu_error;
MenuPicture s_menu_frame;
std::array<MenuState,22> s_menu_states;
// The first automatic save of a session sets the previous one aside: that is the one worth loading after a
// failure, and opening the menu to load it must not be what replaces it.
std::atomic<bool> s_auto_saved{false};
void forget_menu_data(){
 std::lock_guard lock(s_menu_data_mutex);
 s_menu_values.clear();s_menu_details.clear();s_menu_error.clear();
 s_menu_frame={};s_menu_states={};
 s_auto_saved.store(false,std::memory_order_relaxed);
}
void set_menu_error(std::string reason){
 std::lock_guard lock(s_menu_data_mutex);
 s_menu_error=std::move(reason);
}
// The paused game behind the menu, with its aspect ratio and bars as on the screen.
void capture_menu_frame(){
 MenuPicture frame;
 if(!MTGS::IsOpen() || !MTGS::SaveMemorySnapshot(1280,720,true,false,&frame.width,&frame.height,&frame.pixels))frame={};
 std::lock_guard lock(s_menu_data_mutex);
 s_menu_frame=std::move(frame);
}
// Beside the one saved on exit: "SERIAL (CRC).resume.p2s" and "SERIAL (CRC).auto.p2s".
std::string auto_state_path(std::string resume){
 constexpr std::string_view tail=".resume.p2s";
 if(!resume.ends_with(tail))return {};
 resume.resize(resume.size()-tail.size());
 return resume+".auto.p2s";
}
std::string auto_state_to_load(std::string resume){
 std::string path=auto_state_path(std::move(resume));
 if(!path.empty() && s_auto_saved.load(std::memory_order_relaxed))path+=".backup";
 return path;
}
// What the last automatic save held the game for. Unknown until the first one, made with the menu open.
std::atomic<float> s_auto_save_ms{-1.0f};
int auto_save(bool only_if_cheap){
 const auto state=VMManager::GetState();
 if(state!=VMState::Paused && state!=VMState::Running)return UAIBRAIN_PS2_MENU_FAILED;
 const float known=s_auto_save_ms.load(std::memory_order_relaxed);
 if(only_if_cheap && (known<0.0f || known>12.0f)){
  set_menu_error("skipped");
  return UAIBRAIN_PS2_MENU_FAILED;
 }
 const std::string path=auto_state_path(VMManager::GetSaveStateFileName(
  VMManager::GetDiscSerial().c_str(),VMManager::GetDiscCRC(),-1));
 if(path.empty())return UAIBRAIN_PS2_MENU_FAILED;
 set_menu_error({});
 VMManager::WaitForSaveStateFlush();
 bool failed=false;
 const Common::Timer timer;
 // Compressed and written by another thread, as the one on exit. Errors there only reach the log.
 const auto cpu=std::this_thread::get_id();
 VMManager::SaveState(path.c_str(),true,!s_auto_saved.load(std::memory_order_relaxed),[&failed,cpu](const std::string& reason){
  if(std::this_thread::get_id()==cpu){failed=true;set_menu_error(reason);}
  else Console.Error("Automatic state: "+reason);
 });
 const float ms=static_cast<float>(timer.GetTimeMilliseconds());
 if(!failed){
  s_auto_save_ms.store(ms,std::memory_order_relaxed);
  s_auto_saved.store(true,std::memory_order_relaxed);
 }
 Console.WriteLn(fmt::format("Automatic state: {}, held the game for {:.1f} ms",failed?"not saved":"saved",ms));
 return failed?UAIBRAIN_PS2_MENU_FAILED:UAIBRAIN_PS2_MENU_SUCCEEDED;
}
bool list_states(){
 if(!VMManager::HasValidVM())return false;
 const std::string serial=VMManager::GetDiscSerial();
 const u32 crc=VMManager::GetDiscCRC();
 std::array<MenuState,22> states;
 for(u32 i=0;i<states.size();++i){
  const std::string path=i==21?auto_state_to_load(VMManager::GetSaveStateFileName(serial.c_str(),crc,-1)):
   VMManager::GetSaveStateFileName(serial.c_str(),crc,i==0?-1:static_cast<s32>(i>10?i-10:i),i>10);
  FILESYSTEM_STAT_DATA sd;
  if(path.empty() || !FileSystem::StatFile(path.c_str(),&sd))continue;
  auto& state=states[i];
  state.used=true;
  state.modified=static_cast<s64>(sd.ModificationTime);
  auto& picture=state.picture;
  if(!SaveState_ReadScreenshot(path,&picture.width,&picture.height,&picture.pixels) ||
     picture.pixels.size()<static_cast<size_t>(picture.width)*picture.height)picture={}; // Still listed by its date.
 }
 std::lock_guard lock(s_menu_data_mutex);
 s_menu_states=std::move(states);
 return true;
}
// Caller holds the mutex.
int copy_picture(const MenuPicture& picture,uint32_t* width,uint32_t* height,uint8_t* rgba,uint32_t capacity){
 const size_t pixels=static_cast<size_t>(picture.width)*picture.height;
 *width=picture.width;*height=picture.height;
 if(!rgba)return 1;
 if(!pixels || picture.pixels.size()<pixels || capacity<pixels*4)return 0;
 std::memcpy(rgba,picture.pixels.data(),pixels*4);
 return 1;
}
// A failed C ABI callback must not unwind into the Hub's different runtime.
// Keep the VM unavailable until a fresh app launch can rebuild host state.
std::atomic<bool> s_bridge_faulted{false};
// A slow CPU/GS/save join is not a permanent ABI fault. Ownership remains here.
std::atomic<bool> s_release_pending{false};
void bridge_fault(const char* operation) noexcept {
 s_bridge_faulted.store(true,std::memory_order_release);
 OutputDebugStringA(operation);
 OutputDebugStringA("\n");
}
std::mutex s_start_mutex;
bool s_window_bound = false;
extern "C" void uwp_redirect_file_apis_embedded(void);

// UTF-16 from the picker, UTF-8 for PCSX2's FileSystem/VMManager.
std::string utf8_path(const wchar_t* path) {
 if(!path) return {};
 int required=WideCharToMultiByte(CP_UTF8,WC_ERR_INVALID_CHARS,path,-1,nullptr,0,nullptr,nullptr);
 if(required<=1||required>32768)return {};
 std::string bytes(static_cast<std::size_t>(required),'\0');
 if(!WideCharToMultiByte(CP_UTF8,WC_ERR_INVALID_CHARS,path,-1,
                        bytes.data(),required,nullptr,nullptr))return {};
 bytes.pop_back();
 return bytes;
}

int attach_panel(void* abi,uint32_t width,uint32_t height) {
 if(!abi||width<64||height<64||width>4096||height>4096)return 0;
 std::unique_lock<std::mutex> guard(s_start_mutex,std::try_to_lock);
 if(!guard.owns_lock()||s_bridge_faulted.load(std::memory_order_acquire)||
    s_release_pending.load(std::memory_order_acquire))return 0;
 if(s_attached.load())return 1;
 try {
  const auto window=winrt::Windows::UI::Core::CoreWindow::GetForCurrentThread();
  if(!window)return 0;
  const char* error=nullptr;
  if(!VMManager::PerformEarlyHardwareChecks(&error))return 0;
  if(!s_window_bound){
   // The Hub owns this dispatcher. Track even a partially initialized host
   // so the native caller can release it after a failed attach.
   s_window_bound=true;
   UWPHost::SetWindow(window);
  }
  if(!UWPHost::SetXamlSwapChainPanel(abi,width,height))return 0;
  // In the single-package build, PCSX2 is a DLL: its own import table
  // needs the FromApp USB bridge, not the Hub EXE's import table.
  uwp_redirect_file_apis_embedded();
  // SDL native pad and video services initialize in the existing PCSX2 host.
  SDL_SetMainReady();
  if(!UWPHost::InitializeConfig())return 0;
  if(!EmuThread::start())return 0;
  s_attached.store(true);
  return 1;
 } catch(...) {
  return 0;
 }
}
int ready(){
 if(s_bridge_faulted.load(std::memory_order_acquire))return 0;
 try {
  return s_attached.load(std::memory_order_acquire) && g_emu_thread &&
         g_emu_thread->isRunning() && UWPHost::IsCPUThreadInitialized();
 } catch(...) {
  bridge_fault("UAIBRAIN_PS2_CORE_READY_EXCEPTION");
  return 0;
 }
}
UaiBrainPs2BootResultV2 boot_disc(const wchar_t* game,
                                  const wchar_t* saves,int auto_resume) {
 try {
 if(!ready())return UAIBRAIN_PS2_V2_NO_CORE;
 const std::string game_file=utf8_path(game);
 const std::string save_root=utf8_path(saves);
 if(game_file.empty()||save_root.empty()||!FileSystem::FileExists(game_file.c_str()))
  return UAIBRAIN_PS2_V2_INVALID_GAME;
 // Same AppContainer: Hub's own LocalFolder is the preferred save root.
 // For optional user-controlled USB media, validate the restricted folder
 // before passing it to XBSX2's non-destructive home adapter.
 const auto local=winrt::to_string(
  winrt::Windows::Storage::ApplicationData::Current().LocalFolder().Path());
 const bool is_local=(save_root==local);
 if(!is_local&&!UaiBrainHubStorage::SafeHome(save_root))
  return UAIBRAIN_PS2_V2_INVALID_GAME;
 if(VMManager::GetState()!=VMState::Shutdown ||
    UWPHost::GetEmbeddedBootState()==UWPHost::EmbeddedBootState::Starting)
  return UAIBRAIN_PS2_V2_UNSUPPORTED; // Never overwrite a running or queued VM.
 // Configure before the CPU thread begins booting the game. Existing
 // memory cards are COPIED, never destroyed, by HubSharedHome::Configure.
 if(is_local) {
  // Never redirect the emulator to a second app's storage, and do not
  // require a USB drive for users who save in the one Hub AppContainer.
  UaiBrainHubStorage::Configure("");
 } else if(!UaiBrainHubStorage::Configure(save_root)) {
  return UAIBRAIN_PS2_V2_INTERNAL_ERROR;
 }
 // Preserve the previous embedded default (save on exit) when no user override exists.
 const auto session=Path::Combine(local,"jadyx-ps2-session.ini");
 INISettingsInterface preferences(FileSystem::FileExists(session.c_str()) ? session : Path::Combine(local,"jadyx-ps2.ini"));
 int save_on_exit=-1;
 if(preferences.Load()) preferences.GetIntValue("Saves","SaveOnShutdown",&save_on_exit);
 s_save_on_exit.store(save_on_exit!=0,std::memory_order_release);
 VMBootParameters params;
 params.filename=game_file;
 params.fullscreen=true;
 if(auto_resume) {
  std::string state=VMManager::GetSaveStateFileName(game_file.c_str(),-1);
  if(auto_resume==2)state=auto_state_path(std::move(state));
  if(!state.empty() && FileSystem::FileExists(state.c_str()))
   params.save_state=state;
 }
 s_exit_after_boot.store(false,std::memory_order_release);
 s_menu_result.store(UAIBRAIN_PS2_MENU_IDLE,std::memory_order_release);
 forget_menu_data();
 s_boot_queued.store(true,std::memory_order_release);
 try {
  g_emu_thread->startVM(std::move(params));
 } catch(...) {
  s_boot_queued.store(false,std::memory_order_release);
  throw;
 }
 return UAIBRAIN_PS2_V2_BOOT_ACCEPTED;
 } catch(...) {
  bridge_fault("UAIBRAIN_PS2_CORE_BOOT_EXCEPTION");
  return UAIBRAIN_PS2_V2_INTERNAL_ERROR;
 }
}
void pump_ui(){
 if(!s_attached.load()||s_bridge_faulted.load(std::memory_order_acquire))return;
 try {
 UWPHost::ProcessPendingEvents();
 // The user may press B while the game is still being queued/initialized.
 // Honor that exit when the VM first becomes valid; do not leave the player
 // in the game after a visible "saving and returning" message.
 if(UWPHost::GetEmbeddedBootState()==UWPHost::EmbeddedBootState::Failed){
  s_boot_queued.store(false,std::memory_order_release);
  s_exit_after_boot.store(false,std::memory_order_release);
 }
 if(VMManager::HasValidVM()){
  s_boot_queued.store(false,std::memory_order_release);
  if(s_exit_after_boot.exchange(false,std::memory_order_acq_rel) &&
     g_emu_thread){
   g_emu_thread->shutdownVM(s_save_on_exit.load(std::memory_order_acquire));
  }
 }
 } catch(...) {
  bridge_fault("UAIBRAIN_PS2_CORE_POLL_EXCEPTION");
 }
}
int has_vm(){
 if(!s_attached.load()||s_bridge_faulted.load(std::memory_order_acquire))return -1;
 try {
  return VMManager::HasValidVM()?1:0;
 } catch(...) {
  bridge_fault("UAIBRAIN_PS2_CORE_VM_STATE_EXCEPTION");
  return -1;
 }
}
void request_exit(){
 if(!s_attached.load()||!g_emu_thread)return;
 try {
 if(VMManager::HasValidVM()){
  s_exit_after_boot.store(false,std::memory_order_release);
  g_emu_thread->shutdownVM(s_save_on_exit.load(std::memory_order_acquire)); // Memory cards are flushed; resume state follows the Jadyx preference.
 }else if(s_boot_queued.load(std::memory_order_acquire)){
  s_exit_after_boot.store(true,std::memory_order_release);
 }
 } catch(...) {
  bridge_fault("UAIBRAIN_PS2_CORE_EXIT_EXCEPTION");
 }
}
enum class QuickKind { toggle, integer, percent, scale, aspect, aniso };
struct QuickSetting { int id; const char* section; const char* key; QuickKind kind; int lo,hi,step; };
constexpr QuickSetting quick_settings[] = {
 {1,"SPU2/Output","StandardVolume",QuickKind::integer,0,200,5},
 {2,"SPU2/Output","FastForwardVolume",QuickKind::integer,0,200,5},
 {3,"SPU2/Output","OutputMuted",QuickKind::toggle,0,1,1},
 {4,"Framerate","NominalScalar",QuickKind::percent,50,200,10},
 {5,"Framerate","TurboScalar",QuickKind::percent,100,400,25},
 {6,"Framerate","SlomoScalar",QuickKind::percent,10,100,10},
 {7,"EmuCore/GS","SyncToHostRefreshRate",QuickKind::toggle,0,1,1},
 {8,"EmuCore/GS","UseVSyncForTiming",QuickKind::toggle,0,1,1},
 {9,"EmuCore","EnableWideScreenPatches",QuickKind::toggle,0,1,1},
 {10,"EmuCore","EnableNoInterlacingPatches",QuickKind::toggle,0,1,1},
 {11,"EmuCore","EnableCheats",QuickKind::toggle,0,1,1},
 {17,"EmuCore/GS","upscale_multiplier",QuickKind::scale,1,8,1},
 {18,"EmuCore/GS","AspectRatio",QuickKind::aspect,0,5,1},
 {19,"EmuCore/GS","VsyncEnable",QuickKind::toggle,0,1,1},
 {20,"EmuCore/GS","filter",QuickKind::integer,0,3,1},
 {21,"EmuCore/GS","linear_present_mode",QuickKind::integer,0,2,1},
 {22,"EmuCore/GS","deinterlace_mode",QuickKind::integer,0,9,1},
 {23,"EmuCore/GS","MaxAnisotropy",QuickKind::aniso,0,16,1},
 {24,"EmuCore/GS","accurate_blending_unit",QuickKind::integer,0,5,1},
 {25,"EmuCore/GS","texture_preloading",QuickKind::integer,0,2,1},
 {26,"EmuCore/GS","fxaa",QuickKind::toggle,0,1,1},
 {27,"EmuCore/GS","IntegerScaling",QuickKind::toggle,0,1,1},
 {28,"EmuCore/GS","pcrtc_antiblur",QuickKind::toggle,0,1,1},
 {29,"EmuCore/GS","SkipDuplicateFrames",QuickKind::toggle,0,1,1},
 {30,"EmuCore/GS","CASMode",QuickKind::integer,0,2,1},
 {31,"EmuCore/GS","CASSharpness",QuickKind::integer,0,100,5},
 {33,"EmuCore/GS","OsdShowFPS",QuickKind::toggle,0,1,1},
 {34,"EmuCore/GS","OsdShowSpeed",QuickKind::toggle,0,1,1},
 {35,"EmuCore/GS","OsdShowVPS",QuickKind::toggle,0,1,1},
 {36,"EmuCore/GS","OsdShowResolution",QuickKind::toggle,0,1,1},
 {37,"EmuCore/GS","OsdShowCPU",QuickKind::toggle,0,1,1},
 {38,"EmuCore/GS","OsdShowGPU",QuickKind::toggle,0,1,1},
 {39,"EmuCore/GS","OsdShowIndicators",QuickKind::toggle,0,1,1},
 {40,"EmuCore/GS","OsdShowFrameTimes",QuickKind::toggle,0,1,1},
 {41,"EmuCore/GS","OsdShowVersion",QuickKind::toggle,0,1,1},
 {42,"EmuCore/GS","OsdShowHardwareInfo",QuickKind::toggle,0,1,1},
 {43,"EmuCore/GS","OsdShowInputs",QuickKind::toggle,0,1,1},
};
// Called on the CPU thread, with no settings lock held. Drain queued GS
// updates before publishing the actual (possibly clamped) scale to the UI.
float read_effective_scale(){
 if(!MTGS::IsOpen())return 0.0f;
 float applied=0.0f;
 MTGS::RunOnGSThread([&applied](){applied=GSGetEffectiveUpscaleMultiplier();});
 MTGS::WaitGS(false);
 return applied;
}
int read_quick(int id){
 switch(id){
  case 1: return static_cast<int>(EmuConfig.SPU2.StandardVolume);
  case 2: return static_cast<int>(EmuConfig.SPU2.FastForwardVolume);
  case 3: return static_cast<int>(EmuConfig.SPU2.OutputMuted);
  case 4: return static_cast<int>(std::lround(EmuConfig.EmulationSpeed.NominalScalar*100.0f));
  case 5: return static_cast<int>(std::lround(EmuConfig.EmulationSpeed.TurboScalar*100.0f));
  case 6: return static_cast<int>(std::lround(EmuConfig.EmulationSpeed.SlomoScalar*100.0f));
  case 7: return static_cast<int>(EmuConfig.EmulationSpeed.SyncToHostRefreshRate);
  case 8: return static_cast<int>(EmuConfig.EmulationSpeed.UseVSyncForTiming);
  case 9: return static_cast<int>(EmuConfig.EnableWideScreenPatches);
  case 10: return static_cast<int>(EmuConfig.EnableNoInterlacingPatches);
  case 11: return static_cast<int>(EmuConfig.EnableCheats);
  case 17: {
   const float applied=read_effective_scale();
   return applied>=1.0f?static_cast<int>(std::lround(applied)):0;
  }
  case 18: return Host::GetBaseBoolSettingValue("Jadyx","AutoDisplayAspect",false) &&
   EmuConfig.GS.AspectRatio==AspectRatioType::RAuto4_3_3_2 ? 5 : static_cast<int>(EmuConfig.GS.AspectRatio);
  case 19: return static_cast<int>(EmuConfig.GS.VsyncEnable);
  case 20: return static_cast<int>(EmuConfig.GS.TextureFiltering);
  case 21: return static_cast<int>(EmuConfig.GS.LinearPresent);
  case 22: return static_cast<int>(EmuConfig.GS.InterlaceMode);
  case 23: return static_cast<int>(EmuConfig.GS.MaxAnisotropy);
  case 24: return static_cast<int>(EmuConfig.GS.AccurateBlendingUnit);
  case 25: return static_cast<int>(EmuConfig.GS.TexturePreloading);
  case 26: return static_cast<int>(EmuConfig.GS.FXAA);
  case 27: return static_cast<int>(EmuConfig.GS.IntegerScaling);
  case 28: return static_cast<int>(EmuConfig.GS.PCRTCAntiBlur);
  case 29: return static_cast<int>(EmuConfig.GS.SkipDuplicateFrames);
  case 30: return static_cast<int>(EmuConfig.GS.CASMode);
  case 31: return static_cast<int>(EmuConfig.GS.CAS_Sharpness);
  case 33: return static_cast<int>(EmuConfig.GS.OsdShowFPS);
  case 34: return static_cast<int>(EmuConfig.GS.OsdShowSpeed);
  case 35: return static_cast<int>(EmuConfig.GS.OsdShowVPS);
  case 36: return static_cast<int>(EmuConfig.GS.OsdShowResolution);
  case 37: return static_cast<int>(EmuConfig.GS.OsdShowCPU);
  case 38: return static_cast<int>(EmuConfig.GS.OsdShowGPU);
  case 39: return static_cast<int>(EmuConfig.GS.OsdShowIndicators);
  case 40: return static_cast<int>(EmuConfig.GS.OsdShowFrameTimes);
  case 41: return static_cast<int>(EmuConfig.GS.OsdShowVersion);
  case 42: return static_cast<int>(EmuConfig.GS.OsdShowHardwareInfo);
  case 43: return static_cast<int>(EmuConfig.GS.OsdShowInputs);
  default:return 0;
 }
}
void publish_menu_values(){
 std::vector<int> values(48);
 for(const auto& setting:quick_settings)values[setting.id]=read_quick(setting.id);
 std::vector<std::string> details{
  VMManager::GetTitle(false),
  "Serial: "+VMManager::GetDiscSerial(),
  fmt::format("CRC: {:08X}",VMManager::GetDiscCRC()),
  "Version: "+VMManager::GetDiscVersion(),
  "Disc: "+std::string(Path::GetFileName(VMManager::GetDiscPath())), 
 };
 std::lock_guard lock(s_menu_data_mutex);
 s_menu_values=std::move(values);
 s_menu_details=std::move(details);
}
int adjust_quick(int argument){
 s_menu_adjusted_value.store(-1,std::memory_order_release);
 if(argument<0 || argument>=96)return UAIBRAIN_PS2_MENU_FAILED;
 const int id=argument/2, direction=(argument&1)?1:-1;
 const auto it=std::find_if(std::begin(quick_settings),std::end(quick_settings),[id](const auto& s){return s.id==id;});
 if(it==std::end(quick_settings))return UAIBRAIN_PS2_MENU_FAILED;

 const auto& s=*it;
 const int old=read_quick(id);
 int next=std::clamp(old+direction*s.step,s.lo,s.hi);
 if(s.kind==QuickKind::toggle)next=!old;
 else if(s.kind==QuickKind::aniso){
  constexpr int levels[]={0,2,4,8,16};
  int pos=0; while(pos<4 && levels[pos]<old)++pos;
  next=levels[std::clamp(pos+direction,0,4)];
 }else if(s.kind==QuickKind::aspect || (s.kind==QuickKind::integer && s.lo==0 && s.hi<=9 && s.step==1))
  next=(std::clamp(old,s.lo,s.hi)-s.lo+direction+s.hi-s.lo+1)%(s.hi-s.lo+1)+s.lo;
 // The configured CPU value alone does not prove that the GS applied it.
 const auto scale_is_effective=[](int expected){
  return std::abs(read_effective_scale()-static_cast<float>(expected))<0.01f;
 };
 if(next==old && (s.kind!=QuickKind::scale || scale_is_effective(next)))return UAIBRAIN_PS2_MENU_SUCCEEDED;
 std::string previous;
 bool had_value=false;
 bool previous_auto=false,previous_wide=false,previous_explicit_scale=false;
 {
  auto lock=Host::GetSettingsLock();
  auto* base=Host::Internal::GetBaseSettingsLayer();
  if(!base)return UAIBRAIN_PS2_MENU_FAILED;
  had_value=base->GetStringValue(s.section,s.key,&previous);
  switch(s.kind){
   case QuickKind::toggle:base->SetBoolValue(s.section,s.key,next!=0);break;
   case QuickKind::percent:base->SetFloatValue(s.section,s.key,next/100.0f);break;
   case QuickKind::scale:
    previous_explicit_scale=base->GetBoolValue("Jadyx","ExplicitUpscale",false);
    base->SetBoolValue("Jadyx","ExplicitUpscale",true);
    base->SetFloatValue(s.section,s.key,static_cast<float>(next));
    break;
   case QuickKind::aspect:
    previous_auto=base->GetBoolValue("Jadyx","AutoDisplayAspect",false);
    previous_wide=base->GetBoolValue("EmuCore","EnableWideScreenPatches",false);
    base->SetBoolValue("Jadyx","AutoDisplayAspect",next==5);
    base->SetStringValue(s.section,s.key,Pcsx2Config::GSOptions::AspectRatioNames[next==5?1:next]);
    if(next==5)base->SetBoolValue("EmuCore","EnableWideScreenPatches",base->GetBoolValue("Jadyx","WideDisplay",false));
    else if(previous_auto)base->SetBoolValue("EmuCore","EnableWideScreenPatches",false);
    break;
   default:base->SetIntValue(s.section,s.key,next);break;
  }
 }
 VMManager::ApplySettings();
 if(s.kind==QuickKind::scale && next>1 && MTGS::IsOpen()){
  MTGS::WaitGS(false);
  if(GSGetCurrentRenderer()==GSRendererType::SW){
   MTGS::SetSoftwareRendering(false,EmuConfig.GS.InterlaceMode);
   MTGS::WaitGS(false);
  }
 }
 if((s.kind==QuickKind::scale ? scale_is_effective(next)&&std::abs(EmuConfig.GS.UpscaleMultiplier-static_cast<float>(next))<0.01f : read_quick(id)==next)){
  // A speed above 255% has no place in this code and is for the session only.
  s_menu_adjusted_value.store(next<256?id*256+next:-1,std::memory_order_release);
  return UAIBRAIN_PS2_MENU_SUCCEEDED;
 }
 // Per-game settings and game fixes retain precedence.
 // Restore the base value rather than leaving a hidden override for a later boot.
 {
  auto lock=Host::GetSettingsLock();
  auto* base=Host::Internal::GetBaseSettingsLayer();
  if(!base)return UAIBRAIN_PS2_MENU_FAILED;
  if(had_value)base->SetStringValue(s.section,s.key,previous.c_str());
  else base->DeleteValue(s.section,s.key);
  if(s.kind==QuickKind::scale)base->SetBoolValue("Jadyx","ExplicitUpscale",previous_explicit_scale);
  if(s.kind==QuickKind::aspect){
   base->SetBoolValue("Jadyx","AutoDisplayAspect",previous_auto);
   base->SetBoolValue("EmuCore","EnableWideScreenPatches",previous_wide);
  }
 }
 VMManager::ApplySettings();
 return UAIBRAIN_PS2_MENU_FAILED;
}
// Only the owning UI thread submits; the CPU thread executes and publishes results.
bool submit_menu(std::function<int()> action) {
 if(!ready() || !VMManager::HasValidVM() ||
    s_menu_result.load(std::memory_order_acquire)==UAIBRAIN_PS2_MENU_PENDING)return false;
 const int previous=s_menu_result.exchange(UAIBRAIN_PS2_MENU_PENDING,std::memory_order_acq_rel);
 try {
  if(g_emu_thread->queueEmbeddedCommand([action=std::move(action)](){
   int outcome=UAIBRAIN_PS2_MENU_FAILED;
   try {
    if(VMManager::HasValidVM()){outcome=action(); if(VMManager::HasValidVM())publish_menu_values();}
    if(VMManager::GetState()==VMState::Paused && MTGS::IsOpen()) MTGS::PresentCurrentFrame();
   } catch(...) {
    OutputDebugStringA("PS2 native menu command failed\n");
   }
   s_menu_result.store(outcome,std::memory_order_release);
  }))return true;
 } catch(...) {}
 s_menu_result.store(previous,std::memory_order_release);
 return false;
}
bool ui_thread() {
 const auto window=winrt::Windows::UI::Core::CoreWindow::GetForCurrentThread();
 return window && window.Dispatcher().HasThreadAccess();
}
const UaiBrainPs2CoreApiV2 s_api{
 UAIBRAIN_PS2_CORE_ABI_V2,sizeof(UaiBrainPs2CoreApiV2),
 attach_panel,ready,boot_disc,pump_ui,has_vm,request_exit
};
}
// The DLL export is linked/imported into the Hub executable; the only
// installed package is the Hub APPX. This is actual PCSX2 host code, not a stub.
// The preceding header declaration already supplies C linkage and dllexport.
// Repeating __declspec(dllexport) here triggers MSVC C2375.
const UaiBrainPs2CoreApiV2* uaibrain_ps2_core_api_v2(void){
 return &s_api;
}

int uaibrain_ps2_core_session_state_v2(void){
 try {
  if(s_bridge_faulted.load(std::memory_order_acquire))return 3;
  // A completed guest with a pending native join can be released again even
  // if its CPU thread exited just after the first join deadline.
  if(s_release_pending.load(std::memory_order_acquire))return 4;
  if(!s_attached.load(std::memory_order_acquire) || !g_emu_thread || !g_emu_thread->isRunning())return 3;
  // Idle is a live pre-boot session, including CPU initialization in progress.
  // Do not report a terminal failure merely because is_ready() is still false.
  return static_cast<int>(UWPHost::GetEmbeddedBootState());
 } catch(...) {
  bridge_fault("UAIBRAIN_PS2_CORE_STATE_EXCEPTION");
  return 3;
 }
}

int uaibrain_ps2_core_release_v2(void){
 try {
  const auto window=winrt::Windows::UI::Core::CoreWindow::GetForCurrentThread();
  if(!window || !window.Dispatcher().HasThreadAccess()) return 0;
  std::unique_lock<std::mutex> guard(s_start_mutex,std::try_to_lock);
  if(!guard.owns_lock()) return 0;
  if(!s_window_bound) { AraraAchievementMemory::Clear(); return 1; }
  // Do not destroy a VM while boot is pending or while saves are in progress.
  if(g_emu_thread && g_emu_thread->isRunning() &&
     (VMManager::GetState()!=VMState::Shutdown ||
      UWPHost::GetEmbeddedBootState()==UWPHost::EmbeddedBootState::Starting)) return 0;
  s_release_pending.store(true,std::memory_order_release);
  if(!UWPHost::Shutdown()){
   OutputDebugStringA("UAIBRAIN_PS2_CORE_TEARDOWN_PENDING\n");
   return 0; // Still owns resources; a later release may finish joining.
  }
  // CPUThreadShutdown joins save writers and GS before reporting completion.
  AraraAchievementMemory::Clear();
  forget_menu_data();
  s_menu_result.store(UAIBRAIN_PS2_MENU_IDLE,std::memory_order_release);
  s_window_bound=false;
  s_attached.store(false,std::memory_order_release);
  s_boot_queued.store(false,std::memory_order_release);
  s_exit_after_boot.store(false,std::memory_order_release);
  s_release_pending.store(false,std::memory_order_release);
  return 1;
 } catch(...) {
  bridge_fault("UAIBRAIN_PS2_CORE_RELEASE_EXCEPTION");
  return 0;
 }
}

int uaibrain_ps2_core_menu_submit_v2(int command,int slot){
 try {
  if(!ui_thread())return 0;
  if(command==UAIBRAIN_PS2_MENU_CHANGE_DISC || command<UAIBRAIN_PS2_MENU_PAUSE ||
     command>UAIBRAIN_PS2_MENU_AUTO_SAVE)return 0;
  if(command==UAIBRAIN_PS2_MENU_ADJUST_SETTING && (slot<0 || slot>=96))return 0;
  if((command==UAIBRAIN_PS2_MENU_SAVE_SLOT || command==UAIBRAIN_PS2_MENU_LOAD_SLOT ||
      command==UAIBRAIN_PS2_MENU_LOAD_BACKUP) &&
     (slot<(command==UAIBRAIN_PS2_MENU_LOAD_SLOT?0:1)||slot>(command==UAIBRAIN_PS2_MENU_LOAD_SLOT?11:10)))return 0;
  return submit_menu([command,slot]()->int{
   const auto state=VMManager::GetState();
   if(command==UAIBRAIN_PS2_MENU_PAUSE || command==UAIBRAIN_PS2_MENU_RESUME){
    if(state!=VMState::Running && state!=VMState::Paused)return UAIBRAIN_PS2_MENU_FAILED;
    const bool pause=command==UAIBRAIN_PS2_MENU_PAUSE;
    if((state==VMState::Paused)!=pause)VMManager::SetPaused(pause);
    if(pause)capture_menu_frame();
    return VMManager::GetState()==(pause?VMState::Paused:VMState::Running)
      ?UAIBRAIN_PS2_MENU_SUCCEEDED:UAIBRAIN_PS2_MENU_FAILED;
   }
   if(command==UAIBRAIN_PS2_MENU_AUTO_SAVE)return auto_save(slot==1);
   if(state!=VMState::Paused)return UAIBRAIN_PS2_MENU_FAILED;
   switch(command){
    case UAIBRAIN_PS2_MENU_SAVE_SLOT:{
     bool failed=false;
     set_menu_error({});
     // Synchronous compression on CPU thread: success means the native write returned.
     VMManager::WaitForSaveStateFlush();
     VMManager::SaveStateToSlot(slot,false,[&failed](const std::string& reason){
      failed=true;
      set_menu_error(reason);
     });
     list_states(); // Also after a failure: the previous state may have become the backup.
     return failed?UAIBRAIN_PS2_MENU_FAILED:UAIBRAIN_PS2_MENU_SUCCEEDED;
    }
    case UAIBRAIN_PS2_MENU_LOAD_SLOT:
    case UAIBRAIN_PS2_MENU_LOAD_BACKUP:{

     VMManager::WaitForSaveStateFlush();
     Error error;
     if(slot==11){
      const std::string path=auto_state_to_load(VMManager::GetSaveStateFileName(
       VMManager::GetDiscSerial().c_str(),VMManager::GetDiscCRC(),-1));
      if(path.empty() || !FileSystem::FileExists(path.c_str())){
       set_menu_error({});
       return UAIBRAIN_PS2_MENU_FAILED;
      }
      const bool loaded=VMManager::LoadState(path.c_str(),&error);
      set_menu_error(loaded?std::string():error.GetDescription());
      return loaded?UAIBRAIN_PS2_MENU_SUCCEEDED:UAIBRAIN_PS2_MENU_FAILED;
     }
     // The native name for a negative slot is the state saved on exit.
     const bool loaded=VMManager::LoadStateFromSlot(slot?slot:-1,command==UAIBRAIN_PS2_MENU_LOAD_BACKUP,&error);
     set_menu_error(loaded?std::string():error.GetDescription());
     return loaded?UAIBRAIN_PS2_MENU_SUCCEEDED:UAIBRAIN_PS2_MENU_FAILED;
    }
    case UAIBRAIN_PS2_MENU_LIST_STATES:
     VMManager::WaitForSaveStateFlush();
     set_menu_error({});
     return list_states()?UAIBRAIN_PS2_MENU_SUCCEEDED:UAIBRAIN_PS2_MENU_FAILED;
    case UAIBRAIN_PS2_MENU_RESET:
     return VMManager::RequestReset()?UAIBRAIN_PS2_MENU_SUCCEEDED:UAIBRAIN_PS2_MENU_FAILED;
    case UAIBRAIN_PS2_MENU_TOGGLE_LIMITER:

     VMManager::SetLimiterMode(VMManager::GetLimiterMode()==LimiterModeType::Unlimited
       ?LimiterModeType::Nominal:LimiterModeType::Unlimited);
     return UAIBRAIN_PS2_MENU_SUCCEEDED;
    case UAIBRAIN_PS2_MENU_TOGGLE_RENDERER:{
     if(!MTGS::IsOpen())return UAIBRAIN_PS2_MENU_FAILED;
     MTGS::WaitGS(false);
     const bool previous_hardware=GSIsHardwareRenderer();
     MTGS::ToggleSoftwareRendering();
     MTGS::WaitGS(false);
     return MTGS::IsOpen() && GSIsHardwareRenderer()!=previous_hardware
       ?UAIBRAIN_PS2_MENU_SUCCEEDED:UAIBRAIN_PS2_MENU_FAILED;
    }
    case UAIBRAIN_PS2_MENU_ADJUST_SETTING:{
     const int outcome=adjust_quick(slot);
     capture_menu_frame(); // The shape of the picture may be what changed.
     return outcome;
    }
    case UAIBRAIN_PS2_MENU_SWAP_CARDS:{
     if(MemcardBusy::IsBusy() || !EmuConfig.Mcd[0].Enabled || !EmuConfig.Mcd[1].Enabled)return UAIBRAIN_PS2_MENU_FAILED;
     const auto first=EmuConfig.Mcd[0].Filename, second=EmuConfig.Mcd[1].Filename;
     if(first.empty() || second.empty() || _stricmp(first.c_str(),second.c_str())==0)return UAIBRAIN_PS2_MENU_FAILED;
     return FileMcd_Swap() && EmuConfig.Mcd[0].Filename==second && EmuConfig.Mcd[1].Filename==first
       ?UAIBRAIN_PS2_MENU_SUCCEEDED:UAIBRAIN_PS2_MENU_FAILED;
    }
    case UAIBRAIN_PS2_MENU_EJECT_DISC:
     if(MemcardBusy::IsBusy())return UAIBRAIN_PS2_MENU_FAILED;
     return VMManager::ChangeDisc(CDVD_SourceType::NoDisc,{})
       ?UAIBRAIN_PS2_MENU_SUCCEEDED:UAIBRAIN_PS2_MENU_FAILED;
    default:return UAIBRAIN_PS2_MENU_FAILED;
   }
  })?1:0;
 } catch(...) {return 0;}
}

int uaibrain_ps2_core_menu_result_v2(void){
 if(!ready() && s_menu_result.load(std::memory_order_acquire)==UAIBRAIN_PS2_MENU_PENDING)
  return UAIBRAIN_PS2_MENU_FAILED;
 return s_menu_result.load(std::memory_order_acquire);
}

int uaibrain_ps2_core_menu_adjusted_value_v2(void){
 if(!ui_thread()||s_menu_result.load(std::memory_order_acquire)!=UAIBRAIN_PS2_MENU_SUCCEEDED)return -1;
 return s_menu_adjusted_value.exchange(-1,std::memory_order_acq_rel);
}

// Independent metadata read. Never opens a disc in the active VM.
int uaibrain_ps2_core_disc_serial_v2(const char* path,char* output,unsigned capacity){
 try{
  if(!path||!*path||!output||capacity<11)return 0;
  output[0]='\0';
  std::unique_lock<std::mutex> guard(s_start_mutex,std::try_to_lock);
  if(!guard.owns_lock()||s_attached.load(std::memory_order_acquire))return 0;
  InputIsoFile iso;
  Error error;
  if(!iso.Open(path,&error))return 0;
  const auto serial=AraraDisc::ReadSerial([&](std::uint64_t sector,std::array<unsigned char,2048>& block){
   if(sector>=iso.GetBlockCount())return false;
   std::array<unsigned char,CD_FRAMESIZE_RAW> raw{};
   if(iso.ReadSync(raw.data(),static_cast<unsigned>(sector))<0)return false;
   std::copy_n(raw.data()+24,block.size(),block.data());
   return true;
  });
  if(serial.size()!=10)return 0;
  std::memcpy(output,serial.c_str(),11);
  return 1;
 }catch(...){return 0;}
}

int uaibrain_ps2_core_menu_paused_v2(void){
 if(!ready())return -1;
 const auto state=VMManager::GetState();
 return state==VMState::Paused?1:state==VMState::Running?0:-1;
}

int uaibrain_ps2_core_menu_disc_v2(const wchar_t* absolute_disc_path){
 try {
  if(!ui_thread() || !ready())return 0;
  auto path=utf8_path(absolute_disc_path);
  if(path.empty() || !VMManager::IsDiscFileName(path) || !FileSystem::FileExists(path.c_str()))return 0;
  return submit_menu([path=std::move(path)]()mutable->int{
   if(VMManager::GetState()!=VMState::Paused || MemcardBusy::IsBusy())return UAIBRAIN_PS2_MENU_FAILED;
   return VMManager::ChangeDisc(CDVD_SourceType::Iso,std::move(path))
     ?UAIBRAIN_PS2_MENU_SUCCEEDED:UAIBRAIN_PS2_MENU_FAILED;
  })?1:0;
 } catch(...) {return 0;}
}

int uaibrain_ps2_core_menu_exit_save_v2(int save_state){
 try {
  if(!ui_thread() || !ready() || VMManager::GetState()!=VMState::Paused ||
     (save_state!=0 && save_state!=1) ||
     s_menu_result.load(std::memory_order_acquire)==UAIBRAIN_PS2_MENU_PENDING)return 0;
  s_save_on_exit.store(save_state!=0,std::memory_order_release);
  return 1;
 } catch(...) {return 0;}
}

int uaibrain_ps2_core_menu_image_v1(const uint8_t* rgba,uint32_t width,uint32_t height){
 try {
  if(!ui_thread() || !ready())return 0;
  const bool show=width && height;
  if(show && (!rgba || width>4096 || height>4096))return 0;
  std::vector<u32> pixels(show?static_cast<size_t>(width)*height:0);
  if(show)std::memcpy(pixels.data(),rgba,pixels.size()*4);
  return g_emu_thread->queueEmbeddedCommand([width=show?width:0u,height=show?height:0u,pixels=std::move(pixels)]()mutable{
   if(!MTGS::IsOpen())return;
   MTGS::RunOnGSThread([width,height,pixels=std::move(pixels)](){ImGuiManager::SetEmbeddedMenuImage(width,height,pixels);});
   if(VMManager::GetState()==VMState::Paused)MTGS::PresentCurrentFrame();
  })?1:0;
 } catch(...) {return 0;}
}

int uaibrain_ps2_core_menu_present_v1(void){
 try {
  if(!ui_thread() || !ready())return 0;
  return g_emu_thread->queueEmbeddedCommand([](){
   if(VMManager::GetState()==VMState::Paused && MTGS::IsOpen())MTGS::PresentCurrentFrame();
  })?1:0;
 } catch(...) {return 0;}
}

int uaibrain_ps2_core_menu_values_v1(int* output,uint32_t capacity){
 try {
  if(!output)return 0;
  std::lock_guard lock(s_menu_data_mutex);
  const size_t count=std::min<size_t>(s_menu_values.size(),capacity);
  std::copy_n(s_menu_values.begin(),count,output);
  return static_cast<int>(count);
 } catch(...) {return 0;}
}

int uaibrain_ps2_core_menu_details_v1(char* output,uint32_t capacity){
 try {
  if(!output)return 0;
  std::lock_guard lock(s_menu_data_mutex);
  std::string lines;
  for(const auto& line:s_menu_details){if(!lines.empty())lines+='\n';lines+=line;}
  if(lines.size()>=capacity)return 0;
  std::memcpy(output,lines.c_str(),lines.size()+1);
  return static_cast<int>(lines.size());
 } catch(...) {return 0;}
}

int uaibrain_ps2_core_menu_frame_v1(uint32_t* width,uint32_t* height,uint8_t* rgba,uint32_t capacity){
 try {
  if(!width || !height)return 0;
  std::lock_guard lock(s_menu_data_mutex);
  return copy_picture(s_menu_frame,width,height,rgba,capacity);
 } catch(...) {return 0;}
}

int uaibrain_ps2_core_menu_state_v1(uint32_t index,int64_t* modified,uint32_t* width,uint32_t* height,uint8_t* rgba,uint32_t capacity){
 try {
  if(!modified || !width || !height || index>=s_menu_states.size())return 0;
  std::lock_guard lock(s_menu_data_mutex);
  const auto& state=s_menu_states[index];
  if(!state.used)return 0;
  *modified=state.modified;
  return copy_picture(state.picture,width,height,rgba,capacity);
 } catch(...) {return 0;}
}

int uaibrain_ps2_core_menu_error_v1(char* output,uint32_t capacity){
 try {
  if(!output || !capacity)return 0;
  std::lock_guard lock(s_menu_data_mutex);
  const size_t length=std::min<size_t>(s_menu_error.size(),capacity-1);
  std::memcpy(output,s_menu_error.data(),length);
  output[length]='\0';
  return static_cast<int>(length);
 } catch(...) {return 0;}
}

int uaibrain_ps2_core_menu_bind_pad_v1(int port,const signed char* inputs,uint32_t count){
 try {
  if(!ui_thread() || !ready() || port<1 || port>2 || !inputs || count!=24)return 0;
  std::array<int,24> wanted;
  for(size_t i=0;i<wanted.size();++i){
   if(inputs[i]<0 || inputs[i]>24)return 0;
   wanted[i]=inputs[i];
  }
  return submit_menu([port,wanted]()->int{
   if(VMManager::GetState()!=VMState::Paused)return UAIBRAIN_PS2_MENU_FAILED;
   {
    auto lock=Host::GetSettingsLock();
    auto* base=Host::Internal::GetBaseSettingsLayer();
    if(!base)return UAIBRAIN_PS2_MENU_FAILED;
    base->SetStringValue(port==1?"Pad1":"Pad2","Type","DualShock2");
    UWPHost::SetHubPadBindings(*base,static_cast<u32>(port-1),wanted);
   }
   VMManager::ApplySettings(); // Pads, sources and bindings are all read again.
   return UAIBRAIN_PS2_MENU_SUCCEEDED;
  })?1:0;
 } catch(...) {return 0;}
}

int uaibrain_ps2_core_create_hdd_v2(const wchar_t* filename,unsigned gib){
 try {
  std::unique_lock<std::mutex> guard(s_start_mutex,std::try_to_lock);
  if(!guard.owns_lock() || s_attached.load(std::memory_order_acquire) || s_window_bound ||
     s_bridge_faulted.load(std::memory_order_acquire))return 0;
  constexpr unsigned sizes[]={40,80,120,250,500,1000};
  if(std::find(std::begin(sizes),std::end(sizes),gib)==std::end(sizes))return 0;
  const auto name=utf8_path(filename);
  if(name.size()<5 || name.size()>200 || name.find("..")!=std::string::npos ||
     name.find_first_of("/\\:<>\"|?*\r\n")!=std::string::npos ||
     std::any_of(name.begin(),name.end(),[](unsigned char c){return c<32||c==127;}) ||
     _stricmp(name.c_str()+name.size()-4,".raw")!=0)return 0;
  const auto root=winrt::Windows::Storage::ApplicationData::Current().LocalFolder().Path();
  const std::wstring target=std::wstring(root.c_str())+L"\\"+filename;
  const std::wstring staging=target+L".uaibrain-create-"+std::to_wstring(GetCurrentProcessId())+
    L"-"+std::to_wstring(GetTickCount64());
  HANDLE file=CreateFileFromAppW(staging.c_str(),GENERIC_READ|GENERIC_WRITE,0,nullptr,
    CREATE_NEW,FILE_ATTRIBUTE_NORMAL,nullptr);
  if(file==INVALID_HANDLE_VALUE)return 0;
  DWORD transferred=0;
  LARGE_INTEGER size{}; size.QuadPart=static_cast<LONGLONG>(gib)*1024*1024*1024;
  FILE_STANDARD_INFO standard{};
  FILE_BASIC_INFO basic{};
  const bool ok=DeviceIoControl(file,FSCTL_SET_SPARSE,nullptr,0,nullptr,0,&transferred,nullptr) &&
    GetFileInformationByHandleEx(file,FileBasicInfo,&basic,sizeof(basic)) &&
    (basic.FileAttributes&FILE_ATTRIBUTE_SPARSE_FILE) &&
    SetFilePointerEx(file,size,nullptr,FILE_BEGIN) && SetEndOfFile(file) &&
    FlushFileBuffers(file) &&
    GetFileInformationByHandleEx(file,FileStandardInfo,&standard,sizeof(standard)) &&
    standard.EndOfFile.QuadPart==size.QuadPart;
  const bool closed=CloseHandle(file)!=FALSE;
  if(!ok || !closed || !MoveFileFromAppW(staging.c_str(),target.c_str())){
   DeleteFileFromAppW(staging.c_str());
   return 0;
  }
  return 1;
 }catch(...){return 0;}
}

namespace {
bool card_filename(const wchar_t* value){
 const auto name=utf8_path(value);
 return name.size()>4 && name.size()<=200 && name.find("..")==std::string::npos &&
  name.find_first_of("/\\:<>\"|?*\r\n")==std::string::npos &&
  std::none_of(name.begin(),name.end(),[](unsigned char c){return c<32||c==127;}) &&
  (_stricmp(name.c_str()+name.size()-4,".ps2")==0 ||
   _stricmp(name.c_str()+name.size()-4,".mcd")==0 ||
   _stricmp(name.c_str()+name.size()-4,".mc2")==0 ||
   _stricmp(name.c_str()+name.size()-4,".mcr")==0 ||
   _stricmp(name.c_str()+name.size()-4,".bin")==0);
}
std::wstring card_root(){
 const auto root=winrt::Windows::Storage::ApplicationData::Current().LocalFolder().Path();
 return std::wstring(root.c_str())+L"\\memcards";
}
std::wstring card_stage(const std::wstring& target){
 static std::atomic<unsigned> sequence{0};
 return target+L".uaibrain-card-"+std::to_wstring(GetCurrentProcessId())+L"-"+
  std::to_wstring(GetTickCount64())+L"-"+std::to_wstring(sequence.fetch_add(1));
}
bool card_size(LONGLONG size){
 for(const auto n:{131072LL,8388608LL,16777216LL,33554432LL,67108864LL,8650752LL,17301504LL,34603008LL,69206016LL})
  if(size==n)return true;
 return false;
}
bool card_library_available(){
 return !s_attached.load(std::memory_order_acquire)&&!s_window_bound&&
 !s_bridge_faulted.load(std::memory_order_acquire);
}
struct CardHandle {
 HANDLE value{INVALID_HANDLE_VALUE};
 ~CardHandle(){if(value!=INVALID_HANDLE_VALUE)CloseHandle(value);}
 bool Close(){if(value==INVALID_HANDLE_VALUE)return false;const auto h=value;value=INVALID_HANDLE_VALUE;return CloseHandle(h)!=FALSE;}
};
struct CardStage {
 const std::wstring& path;
 bool directory=false;
 bool committed=false;
 ~CardStage(){
  if(committed)return;
  if(directory){try{DeleteFileFromAppW((path+L"\\_pcsx2_superblock").c_str());}catch(...){}RemoveDirectoryFromAppW(path.c_str());}
  else DeleteFileFromAppW(path.c_str());
 }
};
}
int uaibrain_ps2_core_create_card_v2(const wchar_t* filename,int kind){
 try {
  std::unique_lock<std::mutex> guard(s_start_mutex,std::try_to_lock);
  if(!guard.owns_lock()||!card_library_available()||!card_filename(filename)||kind<0||kind>5)return 0;
  const auto root=card_root();
  if(!CreateDirectoryFromAppW(root.c_str(),nullptr)&&GetLastError()!=ERROR_ALREADY_EXISTS)return 0;
  const auto target=root+L"\\"+filename,stage=card_stage(target);
  if(kind==5){
   const auto marker=stage+L"\\_pcsx2_superblock";
   if(!CreateDirectoryFromAppW(stage.c_str(),nullptr))return 0;
   CardStage cleanup{stage,true};
   CardHandle file{CreateFileFromAppW(marker.c_str(),GENERIC_WRITE,0,nullptr,CREATE_NEW,FILE_ATTRIBUTE_NORMAL,nullptr)};
   if(!file.Close()||!MoveFileFromAppW(stage.c_str(),target.c_str()))return 0;
   cleanup.committed=true;return 1;
  }
  constexpr LONGLONG sizes[]={8650752,17301504,34603008,69206016,131072};
  CardHandle file{CreateFileFromAppW(stage.c_str(),GENERIC_WRITE,0,nullptr,CREATE_NEW,FILE_ATTRIBUTE_NORMAL,nullptr)};
  if(file.value==INVALID_HANDLE_VALUE)return 0;
  CardStage cleanup{stage};
  std::array<unsigned char,65536> block;block.fill(0xff);
  LONGLONG remaining=sizes[kind];bool ok=true;
  while(remaining>0){
   DWORD written=0, count=static_cast<DWORD>(std::min<LONGLONG>(remaining,block.size()));
   if(!WriteFile(file.value,block.data(),count,&written,nullptr)||written!=count){ok=false;break;}
   remaining-=written;
  }
  if(ok)ok=FlushFileBuffers(file.value)!=FALSE;
  const bool closed=file.Close();
  if(!ok||!closed||!MoveFileFromAppW(stage.c_str(),target.c_str()))return 0;
  cleanup.committed=true;return 1;
 }catch(...){return 0;}
}
int uaibrain_ps2_core_backup_card_v2(const wchar_t* source_name,const wchar_t* destination_name){
 try {
  std::unique_lock<std::mutex> guard(s_start_mutex,std::try_to_lock);
  if(!guard.owns_lock()||!card_library_available()||!card_filename(source_name)||
    !card_filename(destination_name)||_wcsicmp(source_name,destination_name)==0)return 0;
  const auto root=card_root(),source=root+L"\\"+source_name,target=root+L"\\"+destination_name,stage=card_stage(target);
  CardHandle input{CreateFileFromAppW(source.c_str(),GENERIC_READ,FILE_SHARE_READ,nullptr,
    OPEN_EXISTING,FILE_FLAG_OPEN_REPARSE_POINT,nullptr)};
  if(input.value==INVALID_HANDLE_VALUE)return 0;
  FILE_STANDARD_INFO info{};FILE_BASIC_INFO basic{};
  if(!GetFileInformationByHandleEx(input.value,FileStandardInfo,&info,sizeof(info))||
    !GetFileInformationByHandleEx(input.value,FileBasicInfo,&basic,sizeof(basic))||info.Directory||
    (basic.FileAttributes&FILE_ATTRIBUTE_REPARSE_POINT)||!card_size(info.EndOfFile.QuadPart))return 0;
  CardHandle output{CreateFileFromAppW(stage.c_str(),GENERIC_WRITE,0,nullptr,CREATE_NEW,FILE_ATTRIBUTE_NORMAL,nullptr)};
  if(output.value==INVALID_HANDLE_VALUE)return 0;
  CardStage cleanup{stage};
  std::array<unsigned char,65536> block{};
  auto remaining=info.EndOfFile.QuadPart;bool ok=true;
  while(remaining>0){
   DWORD read=0,written=0;const auto count=static_cast<DWORD>(std::min<LONGLONG>(remaining,block.size()));
   if(!ReadFile(input.value,block.data(),count,&read,nullptr)||read!=count||
      !WriteFile(output.value,block.data(),read,&written,nullptr)||written!=read){ok=false;break;}
   remaining-=read;
  }
  if(ok)ok=FlushFileBuffers(output.value)!=FALSE;
  const bool closed=output.Close();
  if(!ok||!closed||!MoveFileFromAppW(stage.c_str(),target.c_str()))return 0;
  cleanup.committed=true;return 1;
 }catch(...){return 0;}
}

// Catalogue operations are library-only, serialized against attach/release.
// Read native descriptors instead of maintaining a second hardware catalogue.
namespace {
using Catalogue=std::vector<std::pair<std::string,std::string>>;
bool decode_catalogue_token(const char* token,std::string& value){
 value.clear();if(!token)return false;
 const std::string_view t(token);
 if(t.empty()||t=="default")return true;
 if(t.empty()||t.size()>4096||t.size()%2)return false;
 const auto digit=[](char c)->int{return c>='0'&&c<='9'?c-'0':c>='a'&&c<='f'?c-'a'+10:-1;};
 for(size_t i=0;i<t.size();i+=2){
  const int a=digit(t[i]),b=digit(t[i+1]);if(a<0||b<0)return false;
  const unsigned char v=static_cast<unsigned char>(a*16+b);
  if(v<32||v==127)return false;value.push_back(static_cast<char>(v));
 }
 return MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,value.data(),static_cast<int>(value.size()),nullptr,0)>0;
}
std::string encode_catalogue_token(std::string_view value){
 if(value.empty())return "default";
 if(value.size()>2048||std::any_of(value.begin(),value.end(),[](unsigned char c){return c<32||c==127;})||
    !MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,value.data(),static_cast<int>(value.size()),nullptr,0))return {};
 constexpr char hex[]="0123456789abcdef";std::string token;token.reserve(value.size()*2);
 for(unsigned char c:value){token.push_back(hex[c>>4]);token.push_back(hex[c&15]);}return token;
}
bool write_catalogue_label(std::string_view text,wchar_t* label,uint32_t capacity){
 if(!label||!capacity||capacity>4096||text.empty())return false;
 const int n=MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,text.data(),static_cast<int>(text.size()),nullptr,0);
 if(n<=0||static_cast<uint32_t>(n)>=capacity)return false;
 if(MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,text.data(),static_cast<int>(text.size()),label,n)!=n)return false;
 label[n]=0;return true;
}
bool write_catalogue_token(std::string_view text,char* token,uint32_t capacity){
 if(!token||!capacity||capacity>8192||text.empty()||text.size()>=capacity)return false;
 std::memcpy(token,text.data(),text.size());token[text.size()]=0;return true;
}
int publish_catalogue(Catalogue values,int index,char* token,uint32_t tc,wchar_t* label,uint32_t lc){
 Catalogue clean;for(auto& [id,name]:values){
  auto encoded=encode_catalogue_token(id);
  if(encoded.empty()||std::any_of(clean.begin(),clean.end(),[&](const auto& v){return v.first==encoded;}))continue;
  if(name.empty())name=id.empty()?"Default":id;
  clean.emplace_back(std::move(encoded),std::move(name));
 }
 if(clean.size()>256)return -1;
 if(index==-1)return static_cast<int>(clean.size());
 if(index<0||static_cast<size_t>(index)>=clean.size())return -1;
 return write_catalogue_token(clean[index].first,token,tc)&&write_catalogue_label(clean[index].second,label,lc)?1:-1;
}
const char* catalogue_usb_device(int type){
 if(type<1||type>18)return nullptr;
 RegisterDevice::Register();
 const auto device=RegisterDevice::instance().Device(type-1);
 return device?device->TypeName():nullptr;
}
bool catalogue_usb_subtype(const char* device,int subtype){
 if(!device||subtype<0)return false;
 const auto values=USB::GetDeviceSubtypes(device);
 return values.empty()?subtype==0:static_cast<size_t>(subtype)<values.size();
}
int catalogue_binding_kind(InputBindingInfo::Type kind){
 switch(kind){
 case InputBindingInfo::Type::Button:
 case InputBindingInfo::Type::HalfAxis:return 1;
 case InputBindingInfo::Type::Axis:return 2;
 case InputBindingInfo::Type::Motor:return 3;
 // A physical mouse or keyboard is not part of the controller-only Arara workflow.
 case InputBindingInfo::Type::Pointer:
 case InputBindingInfo::Type::Keyboard:return 6;
 default:return 6;
 }
}
}
int uaibrain_ps2_core_audio_options_v2(int backend,int kind,const char* driver_token,int index,char* token,uint32_t tc,wchar_t* label,uint32_t lc){
 try{
  std::unique_lock<std::mutex> lock(s_start_mutex,std::try_to_lock);
  if(!lock.owns_lock()||!card_library_available()||backend<0||backend>=static_cast<int>(AudioBackend::Count)||kind<0||kind>1)return -1;
  const auto native=static_cast<AudioBackend>(backend);
  if(native!=AudioBackend::Cubeb)return publish_catalogue({{"","Default"}},index,token,tc,label,lc);
  auto drivers=AudioStream::GetDriverNames(native);
  if(kind==0)return publish_catalogue(std::move(drivers),index,token,tc,label,lc);
  std::string driver;if(!decode_catalogue_token(driver_token,driver))return -1;
  if(!driver.empty()&&std::none_of(drivers.begin(),drivers.end(),[&](const auto& d){return d.first==driver;}))return -1;
  Catalogue result;
  for(const auto& d:AudioStream::GetOutputDevices(native,driver.c_str()))result.emplace_back(d.name,d.display_name);
  return publish_catalogue(std::move(result),index,token,tc,label,lc);
 }catch(...){return -1;}
}
int uaibrain_ps2_core_usb_subtypes_v2(int type,int index,wchar_t* label,uint32_t capacity){
 try{
  std::unique_lock<std::mutex> lock(s_start_mutex,std::try_to_lock);
  if(!lock.owns_lock()||!card_library_available())return -1;
  if(type==0)return index==-1?0:-1;
  const auto device=catalogue_usb_device(type);if(!device)return -1;
  const auto values=USB::GetDeviceSubtypes(device);if(values.size()>16)return -1;
  if(index==-1)return static_cast<int>(values.size());
  if(index<0||static_cast<size_t>(index)>=values.size())return -1;
  return write_catalogue_label(values[index],label,capacity)?1:-1;
 }catch(...){return -1;}
}
int uaibrain_ps2_core_usb_options_v2(int type,int subtype,const char* setting_name,int index,char* token,uint32_t tc,wchar_t* label,uint32_t lc){
 try{
  std::unique_lock<std::mutex> lock(s_start_mutex,std::try_to_lock);
  if(!lock.owns_lock()||!card_library_available()||!setting_name)return -1;
  const auto device=catalogue_usb_device(type);if(!catalogue_usb_subtype(device,subtype))return -2;
  for(const auto& setting:USB::GetDeviceSettings(device,subtype)){
   if(std::string_view(setting.name)!=setting_name)continue;
   if(setting.type!=SettingInfo::Type::StringList||!setting.get_options)return -2;
   auto values=setting.get_options();
   // Do not fabricate a default endpoint when the device has its own sentinel.
   if(const auto* fallback=setting.default_value;fallback&&std::none_of(values.begin(),values.end(),[&](const auto& v){return v.first==fallback;}))
    values.insert(values.begin(),{fallback,"Default"});
   return publish_catalogue(std::move(values),index,token,tc,label,lc);
  }
  return -2;
 }catch(...){return -1;}
}
int uaibrain_ps2_core_usb_binding_v2(int type,int subtype,int index,char* identity,uint32_t capacity,wchar_t* label,uint32_t lc){
 try{
  std::unique_lock<std::mutex> lock(s_start_mutex,std::try_to_lock);
  if(!lock.owns_lock()||!card_library_available())return -1;
  const auto device=catalogue_usb_device(type);if(!catalogue_usb_subtype(device,subtype))return -1;
  const auto values=USB::GetDeviceBindings(device,subtype);
  if(values.size()>64)return -1;
  if(index==-1)return static_cast<int>(values.size());
  if(index<0||static_cast<size_t>(index)>=values.size())return -1;
  const auto& binding=values[index];
  const auto key=fmt::format("{}:{}:{}:",type,subtype,binding.name);
  if(!write_catalogue_token(key,identity,capacity)||!write_catalogue_label(binding.display_name?binding.display_name:binding.name,label,lc))return -1;
  return catalogue_binding_kind(binding.bind_type);
 }catch(...){return -1;}
}

int uaibrain_ps2_core_bind_achievement_memory_v1(const char* hash,uint32_t crc,
 const uint32_t* addresses,const uint32_t* widths,uint32_t count,
 UaiBrainPs2AchievementMemorySink sink,void* context){
 try{
  std::unique_lock<std::mutex> guard(s_start_mutex,std::try_to_lock);
  if(!guard.owns_lock()||s_boot_queued.load()||VMManager::GetState()!=VMState::Shutdown||
     UWPHost::GetEmbeddedBootState()==UWPHost::EmbeddedBootState::Starting||
     s_bridge_faulted.load())return 0;
  return AraraAchievementMemory::Bind(hash,crc,addresses,widths,count,sink,context)?1:0;
 }catch(...){return 0;}
}
