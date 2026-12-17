#pragma once
// C ABI for the real PCSX2/XBSX2 engine compiled into the *same* Xbox APPX.
// This file is intentionally usable by both C++/CX Hub and C++/WinRT PCSX2.
// WinRT swapchain panel must be supplied on the XAML UI thread.
// SPDX-License-Identifier: GPL-3.0-or-later
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
#define UAIBRAIN_PS2_CORE_ABI_V2 2u
typedef enum UaiBrainPs2BootResultV2 {
 UAIBRAIN_PS2_V2_BOOT_ACCEPTED=0, // queued on CPU thread, not a gameplay claim
 UAIBRAIN_PS2_V2_NO_CORE=1,
 UAIBRAIN_PS2_V2_UNSUPPORTED=2,
 UAIBRAIN_PS2_V2_INVALID_GAME=3,
 UAIBRAIN_PS2_V2_INTERNAL_ERROR=4
} UaiBrainPs2BootResultV2;
typedef struct UaiBrainPs2CoreApiV2 {
 uint32_t abi_version;
 uint32_t struct_size;
 // Receives a borrowed ABI IUnknown* implementing ISwapChainPanelNative.
 // The frontend keeps the SwapChainPanel alive until the engine is stopped.
 // Must be called on the XAML UI thread. Initializes host and CPU thread.
 int (*attach_xaml_surface)(void* panel_abi, uint32_t width, uint32_t height);
 int (*is_ready)(void);
 // Nonblocking: enqueues one disc for the existing CPU thread.
 UaiBrainPs2BootResultV2 (*boot_disc)(
  const wchar_t* absolute_game_path,
  const wchar_t* writable_save_root,
  int request_auto_resume);
 // Called on UI thread periodically; never pumps the CoreDispatcher itself.
 void (*poll_ui)(void);
 // Returns 1 when an active VM exists, 0 when stopped, -1 on error.
 int (*has_active_vm)(void);
 // Asynchronous request to stop VM, saving state when possible.
 void (*request_exit)(void);
} UaiBrainPs2CoreApiV2;
// The original entry point of the embedded PCSX2 DLL. The MSVC linkage and
// storage attribute must be declared ONCE, before the function definition.
// The Hub's no-core stub and consumer see a plain C ABI declaration.
#if defined(_WIN32) && defined(UAIBRAIN_PS2_CORE_PROVIDER_BUILD)
#define UAIBRAIN_PS2_CORE_ENTRY __declspec(dllexport)
#else
#define UAIBRAIN_PS2_CORE_ENTRY
#endif
UAIBRAIN_PS2_CORE_ENTRY const UaiBrainPs2CoreApiV2* uaibrain_ps2_core_api_v2(void);
// Additive native-host exports: the original v2 struct layout is unchanged.
// Idle=0, Starting=1, Active=2 (VM initialized, not first frame), Failed=3,
// Stopped=4. A dead CPU thread or faulted bridge reports Failed.
UAIBRAIN_PS2_CORE_ENTRY int uaibrain_ps2_core_session_state_v2(void);
// UI thread only, after Failed/Stopped/Idle. Joins CPU/GS and detaches host
// callbacks before another engine may acquire the CoreWindow. 1 = released.
UAIBRAIN_PS2_CORE_ENTRY int uaibrain_ps2_core_release_v2(void);
// Optional menu extension, with no changes to UaiBrainPs2CoreApiV2.
// All calls below belong to the XAML UI thread. At most one command in flight.
typedef enum UaiBrainPs2MenuCommandV2 {
 UAIBRAIN_PS2_MENU_PAUSE=1,
 UAIBRAIN_PS2_MENU_RESUME=2,
 UAIBRAIN_PS2_MENU_SAVE_SLOT=3,
 UAIBRAIN_PS2_MENU_LOAD_SLOT=4,
 UAIBRAIN_PS2_MENU_RESET=5,
 UAIBRAIN_PS2_MENU_CHANGE_DISC=6, // use menu_disc_v2, not menu_submit_v2
 UAIBRAIN_PS2_MENU_TOGGLE_LIMITER=7,
 UAIBRAIN_PS2_MENU_TOGGLE_RENDERER=8,
 UAIBRAIN_PS2_MENU_SWAP_CARDS=9,
 UAIBRAIN_PS2_MENU_LOAD_BACKUP=10,
 UAIBRAIN_PS2_MENU_ADJUST_SETTING=11, // slot = quick row * 2 + direction (0 left, 1 right)
 UAIBRAIN_PS2_MENU_EJECT_DISC=12,
 UAIBRAIN_PS2_MENU_LIST_STATES=13 // LOAD_SLOT also accepts slot 0: the state saved on exit
} UaiBrainPs2MenuCommandV2;
typedef enum UaiBrainPs2MenuResultV2 {
 UAIBRAIN_PS2_MENU_IDLE=0,
 UAIBRAIN_PS2_MENU_PENDING=1,
 UAIBRAIN_PS2_MENU_SUCCEEDED=2,
 UAIBRAIN_PS2_MENU_FAILED=3,
 UAIBRAIN_PS2_MENU_HARDCORE=4
} UaiBrainPs2MenuResultV2;
// 1 = accepted, not completed. Slots 1..10 only; save/load require a paused VM.
// A rejected submission leaves the previous result unchanged.
UAIBRAIN_PS2_CORE_ENTRY int uaibrain_ps2_core_menu_submit_v2(int command, int slot);
// Latest command result, valid until next accepted command or session release.
UAIBRAIN_PS2_CORE_ENTRY int uaibrain_ps2_core_menu_result_v2(void);
// Consume successful change as row*256+native_value, or -1.
UAIBRAIN_PS2_CORE_ENTRY int uaibrain_ps2_core_menu_adjusted_value_v2(void);
// -1 = unavailable, 0 = running, 1 = paused.
UAIBRAIN_PS2_CORE_ENTRY int uaibrain_ps2_core_menu_paused_v2(void);
// Read the serial from ISO/CHD metadata without booting. Output capacity >= 11.
UAIBRAIN_PS2_CORE_ENTRY int uaibrain_ps2_core_disc_serial_v2(const char* path,char* output,unsigned capacity);
// Packed overlay snapshot: bit 0 visible; bits 1..3 row; 4..7 slot;
// 8..10 notice (0 none,1 working,2 success,3 failure,4 confirm,5 pausing,6 hardcore restriction);
// 11..12 language (0 English,1 Portuguese,2 Spanish); bit 13 is the high row bit.
// Bit 14 selects session quick settings. Main rows 0..15.
// Quick settings: bits 17..18 select bank 0 general (12 rows), 1 graphics (14), 2 OSD (12).
// ADJUST_SETTING argument = (bank * 16 + row) * 2 + direction.
// Bits 15..16 select detail page (1 properties, 2 achievements, 3 leaderboards).
// Bits 17..31 are the detail list offset, except leaderboard entry mode:
// bit 31 opens entries, bit 30 selects top scores, bits 17..24 board index,
// bits 25..29 entry scroll offset. Zero hides.
UAIBRAIN_PS2_CORE_ENTRY int uaibrain_ps2_core_menu_overlay_v2(uint32_t snapshot);
// Same pending/result protocol. Caller supplies a user-selected native path;
// the engine verifies accessibility and disc format, then uses ChangeDisc.
UAIBRAIN_PS2_CORE_ENTRY int uaibrain_ps2_core_menu_disc_v2(const wchar_t* absolute_disc_path);
// Set the explicit exit preference while paused; request_exit still performs shutdown.
UAIBRAIN_PS2_CORE_ENTRY int uaibrain_ps2_core_menu_exit_save_v2(int save_state);
// Controller mapping over the paused game: the engine draws, the host owns the sequence and reads the pads.
// state: bit 0 visible; 1..3 port; 4..8 step 0..24; 9..11 view (0 release the inputs, 1 press the input,
// 2 recorded, 3 review, 4 release to leave the review); 12 already used; 13 more than one input;
// 14..18 input just recorded (31 none). inputs: count==24 physical inputs, -1 = not yet. Zero state hides.
UAIBRAIN_PS2_CORE_ENTRY int uaibrain_ps2_core_menu_mapping_v1(uint32_t state, const signed char* inputs, uint32_t count);
// Same pending/result protocol, VM paused. Connects the DualShock 2 of port 1 or 2 and gives it
// the 24 physical inputs (0..23, 24 = none) for the running session. The host stores them.
UAIBRAIN_PS2_CORE_ENTRY int uaibrain_ps2_core_menu_bind_pad_v1(int port, const signed char* inputs, uint32_t count);
// Save states as a list with pictures, drawn over the paused game. UAIBRAIN_PS2_MENU_LIST_STATES reads it first.
// State numbers: 0 the one saved on exit, 1..10 the slots, 11..20 the previous version of each slot.
// view: bit 0 visible; 1..2 list (0 load: states 0..10, 1 save: 1..10, 2 load previous: 11..20);
// 3..7 selected row; 8 asking for confirmation; 9 the chosen one is empty. Zero hides and frees the pictures.
UAIBRAIN_PS2_CORE_ENTRY int uaibrain_ps2_core_menu_states_view_v1(uint32_t view);
// Bit n: state n exists, as of the last listing.
UAIBRAIN_PS2_CORE_ENTRY uint32_t uaibrain_ps2_core_menu_states_used_v1(void);
// Why the last save or load failed, UTF-8. Returns its length, 0 = no reason known.
UAIBRAIN_PS2_CORE_ENTRY int uaibrain_ps2_core_menu_error_v1(char* output, uint32_t capacity);
// Create an exclusively owned sparse HDD image in the host library's LocalFolder.
UAIBRAIN_PS2_CORE_ENTRY int uaibrain_ps2_core_create_hdd_v2(const wchar_t* filename, unsigned gib);
// Library-only card operations; no overwrite, no active VM.
UAIBRAIN_PS2_CORE_ENTRY int uaibrain_ps2_core_create_card_v2(const wchar_t* filename, int kind);
UAIBRAIN_PS2_CORE_ENTRY int uaibrain_ps2_core_backup_card_v2(const wchar_t* source_name, const wchar_t* destination_name);
// Offline native catalogues. Index -1 queries count; USB options -2 = not applicable.
UAIBRAIN_PS2_CORE_ENTRY int uaibrain_ps2_core_usb_subtypes_v2(int type, int index, wchar_t* label, uint32_t capacity);
UAIBRAIN_PS2_CORE_ENTRY int uaibrain_ps2_core_audio_options_v2(int backend, int kind, const char* driver_token, int index, char* token, uint32_t token_capacity, wchar_t* label, uint32_t label_capacity);
UAIBRAIN_PS2_CORE_ENTRY int uaibrain_ps2_core_usb_options_v2(int type, int subtype, const char* setting_name, int index, char* token, uint32_t token_capacity, wchar_t* label, uint32_t label_capacity);
UAIBRAIN_PS2_CORE_ENTRY int uaibrain_ps2_core_usb_binding_v2(int type, int subtype, int index, char* identity, uint32_t identity_capacity, wchar_t* label, uint32_t label_capacity);
// Local, read-only samples. Callback must not re-enter the engine; context lives until successful release.
typedef void (*UaiBrainPs2AchievementMemorySink)(void*,uint64_t,const uint32_t*,uint32_t);
UAIBRAIN_PS2_CORE_ENTRY int uaibrain_ps2_core_bind_achievement_memory_v1(
 const char* hash,uint32_t crc,const uint32_t* addresses,const uint32_t* widths,
 uint32_t count,UaiBrainPs2AchievementMemorySink sink,void* context);
#ifdef __cplusplus
}
#endif
