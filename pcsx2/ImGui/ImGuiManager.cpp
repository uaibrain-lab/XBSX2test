// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "GS/Renderers/Common/GSDevice.h"
#include "Config.h"
#include "Counters.h"
#include "GS/GS.h"
#include "Host.h"
#include "IconsFontAwesome.h"
#include "ImGui/FullscreenUI.h"
#include "ImGui/ImGuiFullscreen.h"
#include "ImGui/ImGuiManager.h"
#include "ImGui/ImGuiOverlays.h"
#include "Input/InputManager.h"
#include "MTGS.h"
#include "PerformanceMetrics.h"
#include "SaveState.h"
#include "Recording/InputRecording.h"
#include "VMManager.h"

#include "common/FileSystem.h"
#include "common/Console.h"
#include "common/Easing.h"
#include "common/StringUtil.h"
#include "common/Path.h"
#include "common/Timer.h"

#include "fmt/format.h"
#include "imgui.h"
#include "imgui_freetype.h"
#include "imgui_internal.h"
#include "common/Image.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <ctime>
#include <deque>
#include <mutex>
#include <unordered_map>

#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_MODULE_H

namespace ImGuiManager
{
	struct SoftwareCursor
	{
		std::string image_path;
		std::unique_ptr<GSTexture> texture;
		u32 color;
		float scale;
		float extent_x;
		float extent_y;
		std::pair<float, float> pos;
	};

	static void UpdateScale();
	static void SetStyle();
	static void SetKeyMap();
	static bool LoadFontData();
	static void UnloadFontData();
	static bool AddImGuiFonts();
	static ImFont* AddTextFont();
	static ImFont* AddFixedFont();
	static ImFont* AddOsdFont();
	static bool AddIconFonts();
	static bool AddEmojiFont();
	static void AcquirePendingOSDMessages(Common::Timer::Value current_time);
	static void DrawOSDMessages(Common::Timer::Value current_time);
	static void CreateSoftwareCursorTextures();
	static void UpdateSoftwareCursorTexture(u32 index);
	static void DestroySoftwareCursorTextures();
	static void DrawSoftwareCursor(const SoftwareCursor& sc, const std::pair<float, float>& pos);
	static void DrawSoftwareCursors();
} // namespace ImGuiManager

static float s_global_scale = 1.0f;

static std::string s_font_path;

static FT_Library s_ft_lib = nullptr;

static ImFont* s_standard_font;
static ImFont* s_fixed_font;
static ImFont* s_osd_font;

static std::vector<ImGuiManager::FontInfo> s_font_info;
static std::vector<u8> s_custom_font_data;
static std::vector<u8> s_fixed_font_data;
static std::vector<u8> s_icon_fa_font_data;
static std::vector<u8> s_icon_pf_font_data;

static float s_window_width;
static float s_window_height;
static Common::Timer s_last_render_time;

// cached copies of WantCaptureKeyboard/Mouse, used to know when to dispatch events
static std::atomic_bool s_imgui_wants_keyboard{false};
static std::atomic_bool s_imgui_wants_mouse{false};
static std::atomic_bool s_imgui_wants_text{false};

static bool s_gamepad_swap_noth_west = false;

struct ControllerNavState
{
	bool dpad_h_held = false;
	bool dpad_v_held = false;

	struct AxisState
	{
		float x = 0.0f, y = 0.0f;
		bool x_neg_active = false, x_pos_active = false;
		bool y_neg_active = false, y_pos_active = false;
	};
	AxisState left_stick;
	AxisState right_stick;
};
static std::unordered_map<u32, ControllerNavState> s_controller_nav_states;

// mapping of host key -> imgui key
static std::unordered_map<u32, ImGuiKey> s_imgui_key_map;

static constexpr float OSD_FADE_IN_TIME = 0.1f;
static constexpr float OSD_FADE_OUT_TIME = 0.4f;

// need to keep track of this, so we can reinitialize on renderer switch
static bool s_fullscreen_ui_was_initialized = false;
static bool s_scale_changed = false;

static std::array<ImGuiManager::SoftwareCursor, InputManager::MAX_SOFTWARE_CURSORS> s_software_cursors = {};

void ImGuiManager::SetFonts(std::vector<FontInfo> info)
{
	s_font_info = std::move(info);
	if (ImGui::GetCurrentContext())
	{
		ImGui::EndFrame();

		if (!LoadFontData())
			pxFailRel("Failed to load font data");

		if (!AddImGuiFonts())
			pxFailRel("Failed to create ImGui font text");

		NewFrame();
	}
}

bool ImGuiManager::Initialize()
{
	if (!LoadFontData())
	{
		pxFailRel("Failed to load font data");
		return false;
	}

	s_global_scale = std::max(0.5f, g_gs_device->GetWindowScale() * (GSConfig.OsdScale / 100.0f));
	s_scale_changed = false;

	ImGuiContext& g = *ImGui::CreateContext();

	ImGuiIO& io = ImGui::GetIO();
	io.IniFilename = nullptr;
	io.BackendFlags |= ImGuiBackendFlags_RendererHasVtxOffset | ImGuiBackendFlags_RendererHasTextures | ImGuiBackendFlags_HasGamepad;
	io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
	io.KeyRepeatDelay = 0.5f;
#ifdef __APPLE__
	// For macOS we should use the standard macOS text editing shortcuts
	io.ConfigMacOSXBehaviors = true;
#endif

	ImGuiPlatformIO& platform_io = ImGui::GetPlatformIO();
	platform_io.Platform_GetClipboardTextFn = [](ImGuiContext* ctx) -> const char* {
		static thread_local std::string s_clipboard_text;
		s_clipboard_text = Host::GetTextFromClipboard();
		return s_clipboard_text.c_str();
	};
	platform_io.Platform_SetClipboardTextFn = [](ImGuiContext* ctx, const char* text) {
		if (text)
			Host::CopyTextToClipboard(text);
	};

	g.ConfigNavWindowingKeyNext = ImGuiKey_None;
	g.ConfigNavWindowingKeyPrev = ImGuiKey_None;
	g.ConfigNavWindowingWithGamepad = false;

	s_window_width = static_cast<float>(g_gs_device->GetWindowWidth());
	s_window_height = static_cast<float>(g_gs_device->GetWindowHeight());
	io.DisplayFramebufferScale = ImVec2(1, 1); // We already scale things ourselves, this would double-apply scaling
	io.DisplaySize = ImVec2(s_window_width, s_window_height);

	SetKeyMap();
	SetStyle();

	const bool add_fullscreen_fonts = s_fullscreen_ui_was_initialized;
	pxAssertRel(!FullscreenUI::IsInitialized(), "Fullscreen UI is not initialized on ImGui init");
	if (add_fullscreen_fonts)
	{
		ImGuiFullscreen::UpdateLayoutScale();
		ImGuiFullscreen::UpdateFontScale();
	}

	if (!AddImGuiFonts())
	{
		Host::ReportErrorAsync("ImGuiManager", "Failed to create ImGui font text");
		ImGui::DestroyContext();
		UnloadFontData();
		return false;
	}

	NewFrame();

	// reinitialize fsui if it was previously enabled
	if (add_fullscreen_fonts)
		InitializeFullscreenUI();

	CreateSoftwareCursorTextures();
	return true;
}

bool ImGuiManager::InitializeFullscreenUI()
{
	s_fullscreen_ui_was_initialized = !ImGui::GetCurrentContext() || FullscreenUI::Initialize();
	return s_fullscreen_ui_was_initialized;
}

#ifdef WINRT_XBOX
static void DestroyEmbeddedStates();
#endif

void ImGuiManager::Shutdown(bool clear_state)
{
	DestroySoftwareCursorTextures();

	FullscreenUI::Shutdown(clear_state);
	ImGuiFullscreen::SetFont(nullptr);
	SaveStateSelectorUI::DestroyTextures();
#ifdef WINRT_XBOX
	DestroyEmbeddedStates();
#endif
	if (clear_state)
		s_fullscreen_ui_was_initialized = false;

	g_gs_device->DestroyImGuiTextures();

	if (ImGui::GetCurrentContext())
		ImGui::DestroyContext();

	s_standard_font = nullptr;
	s_fixed_font = nullptr;
	s_osd_font = nullptr;

	if (clear_state)
		UnloadFontData();
}

float ImGuiManager::GetWindowWidth()
{
	return s_window_width;
}

float ImGuiManager::GetWindowHeight()
{
	return s_window_height;
}

void ImGuiManager::WindowResized()
{
	const u32 new_width = g_gs_device ? g_gs_device->GetWindowWidth() : 0;
	const u32 new_height = g_gs_device ? g_gs_device->GetWindowHeight() : 0;

	s_window_width = static_cast<float>(new_width);
	s_window_height = static_cast<float>(new_height);
	ImGui::GetIO().DisplaySize = ImVec2(s_window_width, s_window_height);

	// Scale might have changed as a result of window resize.
	RequestScaleUpdate();

	if (GImGui->NavWindow != nullptr)
		ImGui::NavInitWindow(GImGui->NavWindow, true);
}

void ImGuiManager::RequestScaleUpdate()
{
	if (s_window_width > 0 && s_window_height > 0)
		s_scale_changed = true;
}

void ImGuiManager::ReloadFonts()
{
	if (!ImGui::GetCurrentContext())
		return;

	ImGui::EndFrame();

	if (!LoadFontData())
	{
		pxFailRel("Failed to load font data");
		return;
	}

	if (!AddImGuiFonts())
	{
		pxFailRel("Failed to create ImGui font text");
		return;
	}

	NewFrame();
}

void ImGuiManager::UpdateScale()
{
	const float window_scale = g_gs_device ? g_gs_device->GetWindowScale() : 1.0f;
	const float scale = std::max(window_scale * (EmuConfig.GS.OsdScale / 100.0f), 0.5f);

	if ((!ImGuiFullscreen::UpdateLayoutScale()) && scale == s_global_scale)
		return;

	s_global_scale = scale;
	SetStyle();

	ImGuiFullscreen::UpdateFontScale();

	if (FullscreenUI::IsInitialized())
		FullscreenUI::ReloadSvgResources();
}

void ImGuiManager::NewFrame()
{
	ImGuiIO& io = ImGui::GetIO();
	io.DeltaTime = s_last_render_time.GetTimeSecondsAndReset();

	if (s_scale_changed)
	{
		s_scale_changed = false;
		UpdateScale();
	}

	ImGui::NewFrame();

	// Disable nav input on the implicit (Debug##Default) window. Otherwise we end up requesting keyboard
	// focus when there's nothing there. We use GetCurrentWindowRead() because otherwise it'll make it visible.
	ImGui::GetCurrentWindowRead()->Flags |= ImGuiWindowFlags_NoNavInputs;
	s_imgui_wants_keyboard.store(io.WantCaptureKeyboard, std::memory_order_relaxed);
	s_imgui_wants_mouse.store(io.WantCaptureMouse, std::memory_order_release);

	const bool want_text_input = io.WantTextInput;
	if (s_imgui_wants_text.load(std::memory_order_relaxed) != want_text_input)
	{
		s_imgui_wants_text.store(want_text_input, std::memory_order_release);
		if (want_text_input)
			Host::BeginTextInput();
		else
			Host::EndTextInput();
	}
}

void ImGuiManager::SkipFrame()
{
	ImGui::EndFrame();
	NewFrame();
}

void ImGuiManager::SetStyle()
{
	ImGuiStyle& style = ImGui::GetStyle();
	style = ImGuiStyle();
	style.WindowMinSize = ImVec2(1.0f, 1.0f);

	ImVec4* colors = style.Colors;
	colors[ImGuiCol_Text] = ImVec4(0.95f, 0.96f, 0.98f, 1.00f);
	colors[ImGuiCol_TextDisabled] = ImVec4(0.36f, 0.42f, 0.47f, 1.00f);
	colors[ImGuiCol_WindowBg] = ImVec4(0.11f, 0.15f, 0.17f, 1.00f);
	colors[ImGuiCol_ChildBg] = ImVec4(0.15f, 0.18f, 0.22f, 1.00f);
	colors[ImGuiCol_PopupBg] = ImVec4(0.08f, 0.08f, 0.08f, 0.94f);
	colors[ImGuiCol_Border] = ImVec4(0.08f, 0.10f, 0.12f, 1.00f);
	colors[ImGuiCol_BorderShadow] = ImVec4(0.00f, 0.00f, 0.00f, 0.00f);
	colors[ImGuiCol_FrameBg] = ImVec4(0.20f, 0.25f, 0.29f, 1.00f);
	colors[ImGuiCol_FrameBgHovered] = ImVec4(0.12f, 0.20f, 0.28f, 1.00f);
	colors[ImGuiCol_FrameBgActive] = ImVec4(0.09f, 0.12f, 0.14f, 1.00f);
	colors[ImGuiCol_TitleBg] = ImVec4(0.09f, 0.12f, 0.14f, 0.65f);
	colors[ImGuiCol_TitleBgActive] = ImVec4(0.08f, 0.10f, 0.12f, 1.00f);
	colors[ImGuiCol_TitleBgCollapsed] = ImVec4(0.00f, 0.00f, 0.00f, 0.51f);
	colors[ImGuiCol_MenuBarBg] = ImVec4(0.15f, 0.18f, 0.22f, 1.00f);
	colors[ImGuiCol_ScrollbarBg] = ImVec4(0.02f, 0.02f, 0.02f, 0.39f);
	colors[ImGuiCol_ScrollbarGrab] = ImVec4(0.20f, 0.25f, 0.29f, 1.00f);
	colors[ImGuiCol_ScrollbarGrabHovered] = ImVec4(0.18f, 0.22f, 0.25f, 1.00f);
	colors[ImGuiCol_ScrollbarGrabActive] = ImVec4(0.09f, 0.21f, 0.31f, 1.00f);
	colors[ImGuiCol_CheckMark] = ImVec4(0.28f, 0.56f, 1.00f, 1.00f);
	colors[ImGuiCol_SliderGrab] = ImVec4(0.28f, 0.56f, 1.00f, 1.00f);
	colors[ImGuiCol_SliderGrabActive] = ImVec4(0.37f, 0.61f, 1.00f, 1.00f);
	colors[ImGuiCol_Button] = ImVec4(0.20f, 0.25f, 0.29f, 1.00f);
	colors[ImGuiCol_ButtonHovered] = ImVec4(0.33f, 0.38f, 0.46f, 1.00f);
	colors[ImGuiCol_ButtonActive] = ImVec4(0.27f, 0.32f, 0.38f, 1.00f);
	colors[ImGuiCol_Header] = ImVec4(0.20f, 0.25f, 0.29f, 0.55f);
	colors[ImGuiCol_HeaderHovered] = ImVec4(0.33f, 0.38f, 0.46f, 1.00f);
	colors[ImGuiCol_HeaderActive] = ImVec4(0.27f, 0.32f, 0.38f, 1.00f);
	colors[ImGuiCol_Separator] = ImVec4(0.20f, 0.25f, 0.29f, 1.00f);
	colors[ImGuiCol_SeparatorHovered] = ImVec4(0.33f, 0.38f, 0.46f, 1.00f);
	colors[ImGuiCol_SeparatorActive] = ImVec4(0.27f, 0.32f, 0.38f, 1.00f);
	colors[ImGuiCol_ResizeGrip] = ImVec4(0.26f, 0.59f, 0.98f, 0.25f);
	colors[ImGuiCol_ResizeGripHovered] = ImVec4(0.33f, 0.38f, 0.46f, 1.00f);
	colors[ImGuiCol_ResizeGripActive] = ImVec4(0.27f, 0.32f, 0.38f, 1.00f);
	colors[ImGuiCol_Tab] = ImVec4(0.11f, 0.15f, 0.17f, 1.00f);
	colors[ImGuiCol_TabHovered] = ImVec4(0.33f, 0.38f, 0.46f, 1.00f);
	colors[ImGuiCol_TabSelected] = ImVec4(0.27f, 0.32f, 0.38f, 1.00f);
	colors[ImGuiCol_TabDimmed] = ImVec4(0.11f, 0.15f, 0.17f, 1.00f);
	colors[ImGuiCol_TabDimmedSelected] = ImVec4(0.11f, 0.15f, 0.17f, 1.00f);
	colors[ImGuiCol_PlotLines] = ImVec4(0.61f, 0.61f, 0.61f, 1.00f);
	colors[ImGuiCol_PlotLinesHovered] = ImVec4(1.00f, 0.43f, 0.35f, 1.00f);
	colors[ImGuiCol_PlotHistogram] = ImVec4(0.90f, 0.70f, 0.00f, 1.00f);
	colors[ImGuiCol_PlotHistogramHovered] = ImVec4(1.00f, 0.60f, 0.00f, 1.00f);
	colors[ImGuiCol_TextSelectedBg] = ImVec4(0.26f, 0.59f, 0.98f, 0.35f);
	colors[ImGuiCol_DragDropTarget] = ImVec4(1.00f, 1.00f, 0.00f, 0.90f);
	colors[ImGuiCol_NavCursor] = ImVec4(0.26f, 0.59f, 0.98f, 0.70f);
	colors[ImGuiCol_NavWindowingHighlight] = ImVec4(1.00f, 1.00f, 1.00f, 0.70f);
	colors[ImGuiCol_NavWindowingDimBg] = ImVec4(0.80f, 0.80f, 0.80f, 0.20f);
	colors[ImGuiCol_ModalWindowDimBg] = ImVec4(0.80f, 0.80f, 0.80f, 0.35f);

	style.WindowRounding = 6.0f;
	style.ChildRounding = 6.0f;
	style.PopupRounding = 6.0f;
	style.FrameRounding = 5.0f;
	style.GrabRounding = 5.0f;
	style.TabRounding = 5.0f;
	style.ScrollbarRounding = 5.0f;

	style.ScaleAllSizes(s_global_scale);
}

void ImGuiManager::SetKeyMap()
{
	struct KeyMapping
	{
		ImGuiKey index;
		const char* name;
		const char* alt_name;
	};

	static constexpr KeyMapping mapping[] = {{ImGuiKey_LeftArrow, "Left"}, {ImGuiKey_RightArrow, "Right"}, {ImGuiKey_UpArrow, "Up"},
		{ImGuiKey_DownArrow, "Down"}, {ImGuiKey_PageUp, "PageUp"}, {ImGuiKey_PageDown, "PageDown"}, {ImGuiKey_Home, "Home"},
		{ImGuiKey_End, "End"}, {ImGuiKey_Insert, "Insert"}, {ImGuiKey_Delete, "Delete"}, {ImGuiKey_Backspace, "Backspace"},
		{ImGuiKey_Space, "Space"}, {ImGuiKey_Enter, "Return"}, {ImGuiKey_Escape, "Escape"}, {ImGuiKey_LeftCtrl, "LeftCtrl", "Control"},
		{ImGuiKey_LeftShift, "LeftShift", "Shift"}, {ImGuiKey_LeftAlt, "LeftAlt", "Alt"}, {ImGuiKey_LeftSuper, "Meta", "Super_L"},
		{ImGuiKey_RightCtrl, "RightCtrl"}, {ImGuiKey_RightShift, "RightShift"}, {ImGuiKey_RightAlt, "RightAlt"},
		{ImGuiKey_RightSuper, "Super_R"}, {ImGuiKey_Menu, "Menu"}, {ImGuiKey_0, "0"}, {ImGuiKey_1, "1"}, {ImGuiKey_2, "2"},
		{ImGuiKey_3, "3"}, {ImGuiKey_4, "4"}, {ImGuiKey_5, "5"}, {ImGuiKey_6, "6"}, {ImGuiKey_7, "7"}, {ImGuiKey_8, "8"}, {ImGuiKey_9, "9"},
		{ImGuiKey_A, "A"}, {ImGuiKey_B, "B"}, {ImGuiKey_C, "C"}, {ImGuiKey_D, "D"}, {ImGuiKey_E, "E"}, {ImGuiKey_F, "F"}, {ImGuiKey_G, "G"},
		{ImGuiKey_H, "H"}, {ImGuiKey_I, "I"}, {ImGuiKey_J, "J"}, {ImGuiKey_K, "K"}, {ImGuiKey_L, "L"}, {ImGuiKey_M, "M"}, {ImGuiKey_N, "N"},
		{ImGuiKey_O, "O"}, {ImGuiKey_P, "P"}, {ImGuiKey_Q, "Q"}, {ImGuiKey_R, "R"}, {ImGuiKey_S, "S"}, {ImGuiKey_T, "T"}, {ImGuiKey_U, "U"},
		{ImGuiKey_V, "V"}, {ImGuiKey_W, "W"}, {ImGuiKey_X, "X"}, {ImGuiKey_Y, "Y"}, {ImGuiKey_Z, "Z"}, {ImGuiKey_F1, "F1"},
		{ImGuiKey_F2, "F2"}, {ImGuiKey_F3, "F3"}, {ImGuiKey_F4, "F4"}, {ImGuiKey_F5, "F5"}, {ImGuiKey_F6, "F6"}, {ImGuiKey_F7, "F7"},
		{ImGuiKey_F8, "F8"}, {ImGuiKey_F9, "F9"}, {ImGuiKey_F10, "F10"}, {ImGuiKey_F11, "F11"}, {ImGuiKey_F12, "F12"},
		{ImGuiKey_Apostrophe, "Apostrophe"}, {ImGuiKey_Comma, "Comma"}, {ImGuiKey_Minus, "Minus"}, {ImGuiKey_Period, "Period"},
		{ImGuiKey_Slash, "Slash"}, {ImGuiKey_Semicolon, "Semicolon"}, {ImGuiKey_Equal, "Equal"}, {ImGuiKey_LeftBracket, "BracketLeft"},
		{ImGuiKey_Backslash, "Backslash"}, {ImGuiKey_RightBracket, "BracketRight"}, {ImGuiKey_GraveAccent, "QuoteLeft"},
		{ImGuiKey_CapsLock, "CapsLock"}, {ImGuiKey_ScrollLock, "ScrollLock"}, {ImGuiKey_NumLock, "NumLock"},
		{ImGuiKey_PrintScreen, "PrintScreen"}, {ImGuiKey_Pause, "Pause"}, {ImGuiKey_Keypad0, "Keypad0"}, {ImGuiKey_Keypad1, "Keypad1"},
		{ImGuiKey_Keypad2, "Keypad2"}, {ImGuiKey_Keypad3, "Keypad3"}, {ImGuiKey_Keypad4, "Keypad4"}, {ImGuiKey_Keypad5, "Keypad5"},
		{ImGuiKey_Keypad6, "Keypad6"}, {ImGuiKey_Keypad7, "Keypad7"}, {ImGuiKey_Keypad8, "Keypad8"}, {ImGuiKey_Keypad9, "Keypad9"},
		{ImGuiKey_KeypadDecimal, "KeypadPeriod"}, {ImGuiKey_KeypadDivide, "KeypadDivide"}, {ImGuiKey_KeypadMultiply, "KeypadMultiply"},
		{ImGuiKey_KeypadSubtract, "KeypadMinus"}, {ImGuiKey_KeypadAdd, "KeypadPlus"}, {ImGuiKey_KeypadEnter, "KeypadReturn"},
		{ImGuiKey_KeypadEqual, "KeypadEqual"}};

	s_imgui_key_map.clear();
	for (const KeyMapping& km : mapping)
	{
		std::optional<u32> map(InputManager::ConvertHostKeyboardStringToCode(km.name));
		if (!map.has_value() && km.alt_name)
			map = InputManager::ConvertHostKeyboardStringToCode(km.alt_name);
		if (map.has_value())
			s_imgui_key_map[map.value()] = km.index;
	}
}

bool ImGuiManager::LoadFontData()
{
	const std::string custom_font_path(StringUtil::StripWhitespace(GSConfig.OsdFontPath));
	if (custom_font_path.empty())
	{
		s_custom_font_data.clear();
	}
	else
	{
		std::optional<std::vector<u8>> font_data = FileSystem::ReadBinaryFile(custom_font_path.c_str());
		if (font_data.has_value())
		{
			s_custom_font_data = std::move(font_data.value());
			Console.WriteLn("Using custom OSD font '%s'.", custom_font_path.c_str());
		}
		else
		{
			Console.ErrorFmt("Failed to load custom OSD font '{}'", custom_font_path);
			s_custom_font_data.clear();
		}
	}

	if (s_fixed_font_data.empty())
	{
		std::optional<std::vector<u8>> font_data = FileSystem::ReadBinaryFile(
			EmuFolders::GetOverridableResourcePath("fonts" FS_OSPATH_SEPARATOR_STR "RobotoMono-Medium.ttf").c_str());
		if (!font_data.has_value())
			return false;

		s_fixed_font_data = std::move(font_data.value());
	}

	if (s_icon_fa_font_data.empty())
	{
		std::optional<std::vector<u8>> font_data =
			FileSystem::ReadBinaryFile(EmuFolders::GetOverridableResourcePath("fonts" FS_OSPATH_SEPARATOR_STR "fa-solid-900.ttf").c_str());
		if (!font_data.has_value())
			return false;

		s_icon_fa_font_data = std::move(font_data.value());
	}

	if (s_icon_pf_font_data.empty())
	{
		std::optional<std::vector<u8>> font_data =
			FileSystem::ReadBinaryFile(EmuFolders::GetOverridableResourcePath("fonts" FS_OSPATH_SEPARATOR_STR "promptfont.otf").c_str());
		if (!font_data.has_value())
			return false;

		s_icon_pf_font_data = std::move(font_data.value());
	}

	return true;
}

void ImGuiManager::UnloadFontData()
{
	std::vector<u8>().swap(s_custom_font_data);
	std::vector<u8>().swap(s_fixed_font_data);
	std::vector<u8>().swap(s_icon_fa_font_data);
	std::vector<u8>().swap(s_icon_pf_font_data);
}

static u16 Load16BE(const u8* data)
{
	return (data[0] << 8) | data[1];
}

static u32 Load32BE(const u8* data)
{
	return (data[0] << 24) | (data[1] << 16) | (data[2] << 8) | data[3];
}

// Attempt to find the font index for the given font in its font file
static u32 GetFontIndex(const ImGuiManager::FontInfo& font)
{
	if (!font.face_name)
		return 0; // No face name selected
#define RET_IF_ERR(x) \
	do \
	{ \
		if ((x) != FT_Err_Ok) [[unlikely]] \
		{ \
			assert(0); \
			return 0; \
		} \
	} while (0)
	if (!s_ft_lib)
		RET_IF_ERR(FT_Init_FreeType(&s_ft_lib));
	u32 face_idx = 0;
	FT_Face face;
	RET_IF_ERR(FT_New_Memory_Face(s_ft_lib, font.data.data(), font.data.size(), face_idx, &face));
	FT_Long nfaces = face->num_faces;
	while (static_cast<FT_Long>(face_idx) < nfaces)
	{
		if (0 == strcmp(face->family_name, font.face_name))
			break;
		FT_Done_Face(face);
		RET_IF_ERR(FT_New_Memory_Face(s_ft_lib, font.data.data(), font.data.size(), ++face_idx, &face));
	}
	FT_Done_Face(face);
	if (static_cast<FT_Long>(face_idx) == nfaces)
		return 0; // Couldn't find face, just use first one

	// For fonts with variations, try to find one named "Regular"
	// Getting a list of variation names with FT is painful, easier to just try to load variations until one fails
	u32 variation = 1 << 16;
	for (;; variation += 1 << 16)
	{
		FT_Error err = FT_New_Memory_Face(s_ft_lib, font.data.data(), font.data.size(), face_idx | variation, &face);
		if (err != FT_Err_Ok)
			break;
		bool found = 0 == strcmp(face->style_name, "Regular");
		FT_Done_Face(face);
		if (found)
			return face_idx | variation;
	}
	return face_idx;
#undef RET_IF_ERR
}

// A resonable default font size is recommended
#define FONT_BASE_SIZE 15.0f
#define FONT_LINE_HEIGHT 1.25f
#define FONT_ICON_SIZE (FONT_BASE_SIZE * 1.2f)

ImFont* ImGuiManager::AddTextFont()
{
	// Exclude FA and PF ranges
	// clang-format off
	static constexpr ImWchar range_exclude_icons[] = { 0x2198,0x21a7,0x21b0,0x21b3,0x21ba,0x21c3,0x21ce,0x21d4,0x21dc,0x21e8,0x21f3,0x21f3,0x21f7,0x2202,0x2206,0x2208,0x221a,0x221a,0x227a,0x227f,0x2284,0x2284,0x22bf,0x22c8,0x2349,0x2349,0x235a,0x2367,0x237a,0x237f,0x23b2,0x23b5,0x23cc,0x23cc,0x23f4,0x23f7,0x2427,0x2452,0x2460,0x246b,0x248f,0x248f,0x24f5,0x24ff,0x2605,0x2605,0x2699,0x2699,0x278a,0x278e,0x27f6,0x27f6,0xff21,0xff3a,0x0,0x0 };
	// clang-format on

	std::vector<ImWchar> exclude;
	ImFontConfig cfg;
	cfg.LineHeight = FONT_LINE_HEIGHT;
	cfg.FontDataOwnedByAtlas = false;
	ImFont* res = nullptr;

	for (const FontInfo& info : s_font_info)
	{
		if (info.is_emoji_font)
			continue;
		if (info.exclude_ranges.empty())
		{
			cfg.GlyphExcludeRanges = range_exclude_icons;
		}
		else
		{
			exclude.clear();
			exclude.reserve(info.exclude_ranges.size() + std::size(range_exclude_icons));
			exclude.insert(exclude.end(), info.exclude_ranges.begin(), info.exclude_ranges.end());
			exclude.insert(exclude.end(), std::begin(range_exclude_icons), std::end(range_exclude_icons));
			cfg.GlyphExcludeRanges = exclude.data();
		}
		cfg.FontNo = GetFontIndex(info);
		cfg.SizePixels = FONT_BASE_SIZE;
		ImFont* font = ImGui::GetIO().Fonts->AddFontFromMemoryTTF(const_cast<u8*>(info.data.data()), static_cast<int>(info.data.size()), 0, &cfg, nullptr);
		if (!cfg.MergeMode)
		{
			cfg.MergeMode = true;
			res = font;
		}
	}
	return res;
}

ImFont* ImGuiManager::AddFixedFont()
{
	ImFontConfig cfg;
	cfg.LineHeight = FONT_LINE_HEIGHT;
	cfg.FontDataOwnedByAtlas = false;
	return ImGui::GetIO().Fonts->AddFontFromMemoryTTF(
		s_fixed_font_data.data(), static_cast<int>(s_fixed_font_data.size()), FONT_BASE_SIZE, &cfg, nullptr);
}

ImFont* ImGuiManager::AddOsdFont()
{
	ImFontConfig cfg;
	cfg.LineHeight = FONT_LINE_HEIGHT;
	cfg.FontDataOwnedByAtlas = false;
	if (!s_custom_font_data.empty())
	{
		ImFont* custom = ImGui::GetIO().Fonts->AddFontFromMemoryTTF(
			s_custom_font_data.data(), static_cast<int>(s_custom_font_data.size()), FONT_BASE_SIZE, &cfg, nullptr);
		if (custom)
			return custom;

		Console.ErrorFmt("Failed to add custom OSD font to ImGui atlas");
	}

	return ImGui::GetIO().Fonts->AddFontFromMemoryTTF(
		s_fixed_font_data.data(), static_cast<int>(s_fixed_font_data.size()), FONT_BASE_SIZE, &cfg, nullptr);
}

bool ImGuiManager::AddIconFonts()
{
	// Load FontAwesome after to avoid aliased codepoints overriding promptfont
	{
		// Exclude emojis
		static constexpr ImWchar range_exclude_emojis[] = {0x10000, 0x1ffff, 0x0, 0x0};

		ImFontConfig cfg;
		cfg.MergeMode = true;
		cfg.PixelSnapH = true;
		cfg.GlyphMinAdvanceX = FONT_ICON_SIZE;
		cfg.GlyphMaxAdvanceX = FONT_ICON_SIZE;
		cfg.GlyphExcludeRanges = range_exclude_emojis;
		cfg.FontDataOwnedByAtlas = false;

		if (!ImGui::GetIO().Fonts->AddFontFromMemoryTTF(
				s_icon_pf_font_data.data(), static_cast<int>(s_icon_pf_font_data.size()), FONT_BASE_SIZE * 1.2f, &cfg, nullptr))
		{
			return false;
		}
	}

	{
		// Exclude any characters outside the BMP PUA plane
		static constexpr ImWchar range_exclude_non_bmp[] = {0x1, 0xdfff, 0xf900, 0x10ffff, 0x0, 0x0};

		ImFontConfig cfg;
		cfg.MergeMode = true;
		cfg.PixelSnapH = true;
		cfg.GlyphMinAdvanceX = FONT_ICON_SIZE;
		cfg.GlyphMaxAdvanceX = FONT_ICON_SIZE;
		cfg.GlyphExcludeRanges = range_exclude_non_bmp;
		cfg.FontDataOwnedByAtlas = false;

		if (!ImGui::GetIO().Fonts->AddFontFromMemoryTTF(
				s_icon_fa_font_data.data(), static_cast<int>(s_icon_fa_font_data.size()), FONT_BASE_SIZE * 0.9f, &cfg, nullptr))
		{
			return false;
		}
	}

	return true;
}

bool ImGuiManager::AddEmojiFont()
{
	{
		// ImGui can't correctly handle some Unicode codepoints
		// Remove them to avoid rendering blank/fallback characters
		// See https://github.com/ocornut/imgui/issues/8240
		static ImFontLoader filter_loader;
		filter_loader.Name = "Emoji Preprocessor";
		filter_loader.FontSrcContainsGlyph = [](ImFontAtlas* atlas, ImFontConfig* src, ImWchar codepoint) {
			if (codepoint == 0xfe0e || codepoint == 0xfe0f)
				return true;
			return false;
		};
		filter_loader.FontBakedLoadGlyph = [](ImFontAtlas* atlas, ImFontConfig* src, ImFontBaked* baked, void*, ImWchar codepoint, ImFontGlyph* out_glyph, float* out_advance_x) {
			if (codepoint != 0xfe0e && codepoint != 0xfe0f)
				return false;

			// Metrics only mode
			if (out_advance_x != nullptr)
			{
				*out_advance_x = 0.0f;
				return true;
			}

			out_glyph->Codepoint = codepoint;
			out_glyph->AdvanceX = 0.0f;
			out_glyph->Visible = false;

			return true;
		};

		ImFontConfig cfg;
		StringUtil::Strlcpy(cfg.Name, filter_loader.Name, sizeof(cfg.Name));
		cfg.MergeMode = true;
		cfg.SizePixels = FONT_BASE_SIZE;
		cfg.FontLoader = &filter_loader;
		if (!ImGui::GetIO().Fonts->AddFont(&cfg))
			return false;
	}

	{
		ImFontConfig cfg;
		cfg.MergeMode = true;
		// Set GlyphMin/MaxAdvanceX to allow replacing FA/PF icons.
		cfg.GlyphMinAdvanceX = FONT_ICON_SIZE;
		cfg.GlyphMaxAdvanceX = FONT_ICON_SIZE;
		cfg.FontLoaderFlags |= ImGuiFreeTypeLoaderFlags_LoadColor;
		cfg.FontDataOwnedByAtlas = false;

		for (const FontInfo& info : s_font_info)
		{
			if (!info.is_emoji_font)
				continue;
			cfg.FontNo = GetFontIndex(info);
			if (!ImGui::GetIO().Fonts->AddFontFromMemoryTTF(const_cast<u8*>(info.data.data()), static_cast<int>(info.data.size()), FONT_BASE_SIZE, &cfg, nullptr))
				return false;
		}
	}
	return true;
}

bool ImGuiManager::AddImGuiFonts()
{
	ImGuiIO& io = ImGui::GetIO();
	io.Fonts->Clear();

	s_standard_font = AddTextFont();
	if (!s_standard_font || !AddIconFonts() || !AddEmojiFont())
		return false;

	s_fixed_font = AddFixedFont();
	if (!s_fixed_font || !AddEmojiFont())
		return false;

	s_osd_font = AddOsdFont();
	if (!s_osd_font || !AddIconFonts() || !AddEmojiFont())
		return false;

	ImGuiFullscreen::SetFont(s_standard_font);
	return true;
}

struct OSDMessage
{
	std::string key;
	std::string text;
	Common::Timer::Value start_time;
	Common::Timer::Value move_time;
	float duration;
	float target_y;
	float last_y;
};

static std::deque<OSDMessage> s_osd_active_messages;
static std::deque<OSDMessage> s_osd_posted_messages;
static std::mutex s_osd_messages_lock;

void Host::AddOSDMessage(std::string message, float duration /*= 2.0f*/)
{
	AddKeyedOSDMessage(std::string(), std::move(message), duration);
}

void Host::AddKeyedOSDMessage(std::string key, std::string message, float duration /* = 2.0f */)
{
	if (!key.empty())
		Console.WriteLn(Color_StrongGreen, fmt::format("OSD [{}]: {}", key, message));
	else
		Console.WriteLn(Color_StrongGreen, fmt::format("OSD: {}", message));

	const Common::Timer::Value current_time = Common::Timer::GetCurrentValue();

	OSDMessage msg;
	msg.key = std::move(key);
	msg.text = std::move(message);
	msg.start_time = current_time;
	msg.move_time = current_time;
	msg.duration = duration;
	msg.target_y = -1.0f;
	msg.last_y = -1.0f;

	std::unique_lock<std::mutex> lock(s_osd_messages_lock);
	s_osd_posted_messages.push_back(std::move(msg));
}

void Host::AddIconOSDMessage(std::string key, const char* icon, const std::string_view message, float duration /* = 2.0f */)
{
	if (!key.empty())
		Console.WriteLn(Color_StrongGreen, fmt::format("OSD [{}]: {}", key, message));
	else
		Console.WriteLn(Color_StrongGreen, fmt::format("OSD: {}", message));

	const Common::Timer::Value current_time = Common::Timer::GetCurrentValue();

	OSDMessage msg = {};
	msg.key = std::move(key);
	msg.text = fmt::format("{}  {}", icon, message);
	msg.start_time = current_time;
	msg.move_time = current_time;
	msg.duration = duration;
	msg.target_y = -1.0f;
	msg.last_y = -1.0f;

	std::unique_lock<std::mutex> lock(s_osd_messages_lock);
	s_osd_posted_messages.push_back(std::move(msg));
}

void Host::RemoveKeyedOSDMessage(std::string key)
{
	OSDMessage msg = {};
	msg.key = std::move(key);
	msg.duration = 0.0f;

	std::unique_lock<std::mutex> lock(s_osd_messages_lock);
	s_osd_posted_messages.push_back(std::move(msg));
}

void Host::ClearOSDMessages()
{
	{
		std::unique_lock<std::mutex> lock(s_osd_messages_lock);
		s_osd_posted_messages.clear();
	}

	s_osd_active_messages.clear();
}

void ImGuiManager::AcquirePendingOSDMessages(Common::Timer::Value current_time)
{
	std::atomic_thread_fence(std::memory_order_consume);
	if (s_osd_posted_messages.empty())
		return;
	std::unique_lock lock(s_osd_messages_lock);
	for (;;)
	{
		if (s_osd_posted_messages.empty())
			break;

		if (GSConfig.OsdMessagesPos != OsdOverlayPos::None)
		{
			OSDMessage& new_msg = s_osd_posted_messages.front();
			std::deque<OSDMessage>::iterator iter;
			if (!new_msg.key.empty() && (iter = std::find_if(s_osd_active_messages.begin(), s_osd_active_messages.end(),
											 [&new_msg](const OSDMessage& other) {
												 return new_msg.key == other.key;
											 })) != s_osd_active_messages.end())
			{
				iter->text = std::move(new_msg.text);
				iter->duration = new_msg.duration;

				// Don't fade it in again
				const float time_passed =
					static_cast<float>(Common::Timer::ConvertValueToSeconds(current_time - iter->start_time));
				iter->start_time =
					current_time - Common::Timer::ConvertSecondsToValue(std::min(time_passed, OSD_FADE_IN_TIME));
			}
			else
			{
				s_osd_active_messages.push_back(std::move(new_msg));
			}
		}
		s_osd_posted_messages.pop_front();

		static constexpr size_t MAX_ACTIVE_OSD_MESSAGES = 512;
		if (s_osd_active_messages.size() > MAX_ACTIVE_OSD_MESSAGES)
			s_osd_active_messages.pop_front();
	}
}

void ImGuiManager::DrawOSDMessages(Common::Timer::Value current_time)
{
	static constexpr float MOVE_DURATION = 0.5f;

	ImFont* const font = s_standard_font;
	const float font_size = GetFontSizeStandard();
	const float scale = s_global_scale;
	const float spacing = std::ceil(5.0f * scale);
	const float margin = std::ceil(GSConfig.OsdMargin * scale);
	const float padding = std::ceil(8.0f * scale);
	const float rounding = std::ceil(5.0f * scale);
	const float max_width = s_window_width - (margin + padding) * 2.0f;

	float position_y = margin;
	switch (GSConfig.OsdMessagesPos)
	{
		case OsdOverlayPos::TopLeft:
		case OsdOverlayPos::TopCenter:
		case OsdOverlayPos::TopRight:
			position_y = margin;
			break;

		case OsdOverlayPos::CenterLeft:
		case OsdOverlayPos::Center:
		case OsdOverlayPos::CenterRight:
			position_y = s_window_height * 0.5f;
			break;

		case OsdOverlayPos::BottomLeft:
		case OsdOverlayPos::BottomCenter:
		case OsdOverlayPos::BottomRight:
			// For bottom positions, start from the bottom and let messages stack upward
			position_y = s_window_height - margin;
			break;

		case OsdOverlayPos::None:
		default:
			position_y = margin;
			break;
	}

	auto iter = s_osd_active_messages.begin();
	while (iter != s_osd_active_messages.end())
	{
		OSDMessage& msg = *iter;
		const float time_passed = static_cast<float>(Common::Timer::ConvertValueToSeconds(current_time - msg.start_time));
		if (time_passed >= msg.duration)
		{
			iter = s_osd_active_messages.erase(iter);
			continue;
		}

		++iter;

		u8 opacity;
		if (time_passed < OSD_FADE_IN_TIME)
			opacity = static_cast<u8>((time_passed / OSD_FADE_IN_TIME) * 255.0f);
		else if (time_passed > (msg.duration - OSD_FADE_OUT_TIME))
			opacity = static_cast<u8>(std::min((msg.duration - time_passed) / OSD_FADE_OUT_TIME, 1.0f) * 255.0f);
		else
			opacity = 255;

		const float expected_y = position_y;
		float actual_y = msg.last_y;
		if (msg.target_y != expected_y)
		{
			if (msg.last_y < 0.0f)
			{
				// First showing.
				msg.last_y = expected_y;
			}
			else
			{
				// We got repositioned, probably due to another message above getting removed.
				const float time_since_move =
					static_cast<float>(Common::Timer::ConvertValueToSeconds(current_time - msg.move_time));
				const float frac = Easing::OutExpo(time_since_move / MOVE_DURATION);
				msg.last_y = std::floor(msg.last_y - ((msg.last_y - msg.target_y) * frac));
			}
			msg.move_time = current_time;
			msg.target_y = expected_y;
			actual_y = msg.last_y;
		}
		else if (actual_y != expected_y)
		{
			const float time_since_move =
				static_cast<float>(Common::Timer::ConvertValueToSeconds(current_time - msg.move_time));
			if (time_since_move >= MOVE_DURATION)
			{
				msg.move_time = current_time;
				msg.last_y = msg.target_y;
				actual_y = msg.last_y;
			}
			else
			{
				const float frac = Easing::OutExpo(time_since_move / MOVE_DURATION);
				actual_y = std::floor(msg.last_y - ((msg.last_y - msg.target_y) * frac));
			}
		}

		if (actual_y >= s_window_height)
			break;

		const ImVec2 text_size(
			font->CalcTextSizeA(font_size, max_width, max_width, msg.text.c_str(), msg.text.c_str() + msg.text.length()));
		const ImVec2 size(text_size.x + padding * 2.0f, text_size.y + padding * 2.0f);

		// For bottom positions, adjust actual_y to try to account for message height
		float final_y = actual_y;
		if (GSConfig.OsdMessagesPos == OsdOverlayPos::BottomLeft ||
			GSConfig.OsdMessagesPos == OsdOverlayPos::BottomCenter ||
			GSConfig.OsdMessagesPos == OsdOverlayPos::BottomRight)
		{
			final_y = actual_y - size.y;
		}

		const ImVec2 base_pos = CalculateOSDPosition(GSConfig.OsdMessagesPos, margin, size, s_window_width, s_window_height);
		const ImVec2 pos(base_pos.x, final_y);
		const ImVec4 text_rect(pos.x + padding, pos.y + padding, pos.x + size.x - padding, pos.y + size.y - padding);

		ImDrawList* dl = ImGui::GetBackgroundDrawList();
		dl->AddRectFilled(pos, ImVec2(pos.x + size.x, pos.y + size.y), IM_COL32(0x21, 0x21, 0x21, opacity), rounding);
		dl->AddRect(pos, ImVec2(pos.x + size.x, pos.y + size.y), IM_COL32(0x48, 0x48, 0x48, opacity), rounding);
		dl->AddText(font, font_size, ImVec2(text_rect.x, text_rect.y), IM_COL32(0xff, 0xff, 0xff, opacity), msg.text.c_str(),
			msg.text.c_str() + msg.text.length(), max_width, &text_rect);

		// Stack direction depends on the position upward for bottom positions, downward for others
		if (GSConfig.OsdMessagesPos == OsdOverlayPos::BottomLeft ||
			GSConfig.OsdMessagesPos == OsdOverlayPos::BottomCenter ||
			GSConfig.OsdMessagesPos == OsdOverlayPos::BottomRight)
		{
			position_y -= (size.y + spacing); // Stack upward for bottom positions
		}
		else
		{
			position_y += size.y + spacing; // Stack downward for top/center positions
		}
	}
}

#ifdef WINRT_XBOX
static std::atomic<u32> s_embedded_menu_snapshot{0};
static std::mutex s_embedded_menu_values_mutex;
static std::vector<int> s_embedded_menu_values;
static std::vector<std::string> s_embedded_game_details;

void ImGuiManager::SetEmbeddedMenuValues(std::vector<int> values, std::vector<std::string> details)
{
	std::lock_guard lock(s_embedded_menu_values_mutex);
	s_embedded_menu_values = std::move(values);
	s_embedded_game_details = std::move(details);
}

bool ImGuiManager::SetEmbeddedMenuSnapshot(u32 snapshot)
{
	return s_embedded_menu_snapshot.exchange(snapshot, std::memory_order_acq_rel) != snapshot;
}

static std::mutex s_embedded_mapping_mutex;
static u32 s_embedded_mapping{0};
static std::array<signed char, 24> s_embedded_mapping_inputs{};

bool ImGuiManager::SetEmbeddedMapping(u32 state, const std::array<signed char, 24>& inputs)
{
	std::lock_guard lock(s_embedded_mapping_mutex);
	const bool changed = s_embedded_mapping != state || s_embedded_mapping_inputs != inputs;
	s_embedded_mapping = state;
	s_embedded_mapping_inputs = inputs;
	return changed;
}

// States of the running game: 0 saved on exit, 1..10 the slots, 11..20 the previous version of each.
struct EmbeddedState
{
	bool used = false;
	std::string when;
	u32 width = 0, height = 0;
	std::vector<u32> pixels; // Only until the picture is on the GPU.
	std::unique_ptr<GSTexture> picture;
};
using EmbeddedStates = std::array<EmbeddedState, 21>;
static EmbeddedStates s_embedded_states; // GS thread only.
static std::atomic<u32> s_embedded_states_used{0};
static std::atomic<u32> s_embedded_states_view{0};
static std::mutex s_embedded_menu_error_mutex;
static std::string s_embedded_menu_error;

static void ReplaceEmbeddedStates(EmbeddedStates states)
{
	for (EmbeddedState& state : s_embedded_states)
	{
		if (state.picture)
			g_gs_device->Recycle(state.picture.release());
	}
	s_embedded_states = std::move(states);
	for (EmbeddedState& state : s_embedded_states)
	{
		if (state.pixels.empty())
			continue;
		state.picture.reset(g_gs_device->CreateTexture(state.width, state.height, 1, GSTexture::Format::Color));
		if (state.picture && !state.picture->Update(GSVector4i(0, 0, state.width, state.height), state.pixels.data(), sizeof(u32) * state.width))
			g_gs_device->Recycle(state.picture.release());
		state.pixels = {};
	}
}

static void DestroyEmbeddedStates()
{
	ReplaceEmbeddedStates({});
}

bool ImGuiManager::ListEmbeddedStates()
{
	if (!VMManager::HasValidVM() || !MTGS::IsOpen())
		return false;
	const std::string serial = VMManager::GetDiscSerial();
	const u32 crc = VMManager::GetDiscCRC();
	auto states = std::make_shared<EmbeddedStates>(); // The GS queue copies its functions.
	u32 used = 0;
	for (u32 i = 0; i < states->size(); i++)
	{
		const std::string path = VMManager::GetSaveStateFileName(serial.c_str(), crc,
			i == 0 ? -1 : static_cast<s32>(i > 10 ? i - 10 : i), i > 10);
		FILESYSTEM_STAT_DATA sd;
		if (path.empty() || !FileSystem::StatFile(path.c_str(), &sd))
			continue;
		EmbeddedState& state = (*states)[i];
		state.used = true;
		used |= 1u << i;
		const std::time_t modified = sd.ModificationTime;
		std::tm local = {};
#ifdef _MSC_VER
		localtime_s(&local, &modified);
#else
		localtime_r(&modified, &local);
#endif
		char when[32];
		if (std::strftime(when, sizeof(when), "%d/%m/%Y  %H:%M", &local))
			state.when = when;
		if (!SaveState_ReadScreenshot(path, &state.width, &state.height, &state.pixels) ||
			state.pixels.size() < static_cast<size_t>(state.width) * state.height)
			state.pixels.clear(); // Still listed by its date.
	}
	MTGS::RunOnGSThread([states]() { ReplaceEmbeddedStates(std::move(*states)); });
	s_embedded_states_used.store(used, std::memory_order_release);
	return true;
}

void ImGuiManager::ClearEmbeddedStates()
{
	MTGS::RunOnGSThread([]() { ReplaceEmbeddedStates({}); });
	s_embedded_states_used.store(0, std::memory_order_release);
}

bool ImGuiManager::SetEmbeddedStatesView(u32 view)
{
	return s_embedded_states_view.exchange(view, std::memory_order_acq_rel) != view;
}

u32 ImGuiManager::EmbeddedStatesUsed()
{
	return s_embedded_states_used.load(std::memory_order_acquire);
}

void ImGuiManager::SetEmbeddedMenuError(std::string reason)
{
	std::lock_guard lock(s_embedded_menu_error_mutex);
	s_embedded_menu_error = std::move(reason);
}

std::string ImGuiManager::EmbeddedMenuError()
{
	std::lock_guard lock(s_embedded_menu_error_mutex);
	return s_embedded_menu_error;
}

// Draw only; controller events and commands belong to the Arara host.
static void DrawEmbeddedMenu()
{
	const u32 snapshot = s_embedded_menu_snapshot.load(std::memory_order_acquire);
	if (!(snapshot & 1u) || !VMManager::HasValidVM() || !s_standard_font)
		return;
	const unsigned selected = ((snapshot >> 1) & 7u) | ((snapshot >> 10) & 8u);
	const unsigned notice = (snapshot >> 8) & 7u;
	const unsigned language = (snapshot >> 11) & 3u;
	const unsigned detail = (snapshot >> 15) & 3u;
	const unsigned category = (snapshot >> 17) & 7u;
	const bool quick = (snapshot & (1u << 14)) != 0;
	const auto tr = [language](const char* en, const char* pt, const char* es) {
		return language == 1 ? pt : language == 2 ? es : en;
	};
	const char* labels[] = {
		tr("Resume", "Continuar", "Continuar"), tr("Save state", "Salvar estado", "Guardar estado"),
		tr("Load state", "Carregar estado", "Cargar estado"), tr("Reset game", "Reiniciar jogo", "Reiniciar juego"),
		tr("Change disc", "Trocar disco", "Cambiar disco"), tr("Save and exit", "Salvar e sair", "Guardar y salir"),
		tr("Exit without state", "Sair sem salvar estado", "Salir sin guardar estado"),
		tr("Speed limiter", "Limite de velocidade", "Límite de velocidad"),
		tr("Switch renderer", "Trocar renderizador", "Cambiar renderizador"),
		tr("Swap memory cards", "Inverter memory cards", "Intercambiar tarjetas"),
		tr("Load backup", "Carregar backup", "Cargar copia"),
		tr("Graphics and audio", "Gráficos e áudio", "Gráficos y audio"),
		tr("Eject disc", "Ejetar disco", "Expulsar disco"),
		tr("Game properties", "Propriedades do jogo", "Propiedades del juego"),
		tr("Map controller 1", "Mapear controle 1", "Asignar mando 1"), tr("Map controller 2", "Mapear controle 2", "Asignar mando 2")
	};
	const unsigned groups[6][7] = {{0,1,11,13,3,5},{1,2,10,9},{11,1,2,14,15,7,8},{13},{3,4,12},{5,6}};
	const unsigned lengths[] = {6,4,7,1,3,2};
	const char* categories[] = {labels[0], tr("Saves", "Salvamentos", "Guardados"),
		tr("Settings", "Configurações", "Configuración"), tr("Game information", "Informações do jogo", "Información del juego"),
		tr("System", "Sistema", "Sistema"), tr("Exit", "Sair", "Salir")};
	const char* notices[] = {"", tr("Working...", "Aguarde...", "Procesando..."),
		tr("Completed", "Concluído", "Completado"), tr("Action unavailable or failed", "Ação indisponível ou falhou", "Acción no disponible o fallida"),
		tr("Press A again to confirm", "Pressione A novamente para confirmar", "Pulsa A otra vez para confirmar"),
		tr("Pausing...", "Pausando...", "Pausando..."),
		tr("Saved for this game", "Salvo para este jogo", "Guardado para este juego"),
		tr("Could not save settings", "Não foi possível salvar", "No se pudo guardar")};
	const ImVec2 screen = ImGui::GetIO().DisplaySize;
	if (screen.x <= 0 || screen.y <= 0)
		return;
	const float scale = std::min(screen.x / 1280.0f, screen.y / 720.0f);
	const float x = (screen.x-1280*scale)*0.5f+48*scale;
	const float y = (screen.y - 580.0f * scale) * 0.5f;
	auto* draw = ImGui::GetForegroundDrawList();
	draw->AddRectFilled(ImVec2(0, 0), screen, IM_COL32(0, 0, 0, 45));
	draw->AddRectFilled(ImVec2(x+4*scale,y+8*scale), ImVec2(x+704*scale,y+588*scale), IM_COL32(0,0,0,100), 20*scale);
	draw->AddRectFilled(ImVec2(x, y), ImVec2(x + 700 * scale, y + 580 * scale), IM_COL32(19, 21, 24, 250), 20 * scale);
	draw->AddRect(ImVec2(x,y),ImVec2(x+700*scale,y+580*scale),IM_COL32(63,70,82,255),20*scale);
	const auto row = [&](float dy,bool focused){
		draw->AddRectFilled(ImVec2(x+20*scale,y+dy*scale),ImVec2(x+680*scale,y+(dy+48)*scale),
			focused?IM_COL32(48,58,70,255):IM_COL32(29,32,38,255),10*scale);
		if(focused){
			draw->AddRect(ImVec2(x+20*scale,y+dy*scale),ImVec2(x+680*scale,y+(dy+48)*scale),IM_COL32(139,216,232,220),10*scale);
			draw->AddRectFilled(ImVec2(x+24*scale,y+(dy+11)*scale),ImVec2(x+28*scale,y+(dy+37)*scale),IM_COL32(139,216,232,255),2*scale);
		}
	};
	const auto text = [&](float dx, float dy, const char* label, float size, u32 color = IM_COL32(245,245,247,255)) {
		draw->AddText(s_standard_font, size * scale, ImVec2(x + dx * scale, y + dy * scale), color, label);
	};
	text(28, 18, "ARARA", 28);
	u32 mapping;
	std::array<signed char, 24> mapped;
	{
		std::lock_guard lock(s_embedded_mapping_mutex);
		mapping = s_embedded_mapping;
		mapped = s_embedded_mapping_inputs;
	}
	if (mapping & 1u)
	{
		// PS2 buttons and the physical inputs, both in the order the Arara frontend stores them.
		const char* const buttons[24] = {tr("Cross","Cruz","Cruz"),tr("Circle","Círculo","Círculo"),tr("Square","Quadrado","Cuadrado"),tr("Triangle","Triângulo","Triángulo"),
			"L1","R1","L2","R2","L3","R3","Select","Start",
			tr("D-pad up","Direcional cima","Cruceta arriba"),tr("D-pad down","Direcional baixo","Cruceta abajo"),tr("D-pad left","Direcional esq.","Cruceta izq."),tr("D-pad right","Direcional dir.","Cruceta der."),
			tr("Left stick up","Analógico E cima","Stick izq. arriba"),tr("Left stick down","Analógico E baixo","Stick izq. abajo"),tr("Left stick left","Analógico E esq.","Stick izq. izq."),tr("Left stick right","Analógico E dir.","Stick izq. der."),
			tr("Right stick up","Analógico D cima","Stick der. arriba"),tr("Right stick down","Analógico D baixo","Stick der. abajo"),tr("Right stick left","Analógico D esq.","Stick der. izq."),tr("Right stick right","Analógico D dir.","Stick der. der.")};
		const char* const physical[24] = {"A","B","X","Y","LB","RB","LT","RT","LS","RS","View","Menu",
			tr("D-pad up","Dir. cima","Cruz arr."),tr("D-pad down","Dir. baixo","Cruz abj."),tr("D-pad left","Dir. esq.","Cruz izq."),tr("D-pad right","Dir. dir.","Cruz der."),
			tr("LS up","LS cima","LS arr."),tr("LS down","LS baixo","LS abj."),tr("LS left","LS esq.","LS izq."),tr("LS right","LS dir.","LS der."),
			tr("RS up","RS cima","RS arr."),tr("RS down","RS baixo","RS abj."),tr("RS left","RS esq.","RS izq."),tr("RS right","RS dir.","RS der.")};
		const unsigned port = (mapping >> 1) & 7u, step = (mapping >> 4) & 31u, view = (mapping >> 9) & 7u, last = (mapping >> 14) & 31u;
		const u32 accent = IM_COL32(139,216,232,255), muted = IM_COL32(173,184,198,255);
		const auto title = fmt::format("{} {}", tr("Map controller","Mapear controle","Asignar mando"), port);
		text(28, 55, title.c_str(), 20, muted);
		const auto progress = fmt::format("{} / 24", std::min(step + 1, 24u));
		draw->AddRectFilled(ImVec2(x+28*scale,y+90*scale),ImVec2(x+672*scale,y+96*scale),IM_COL32(29,32,38,255),3*scale);
		if (step)
			draw->AddRectFilled(ImVec2(x+28*scale,y+90*scale),ImVec2(x+(28+644*std::min(step,24u)/24.0f)*scale,y+96*scale),accent,3*scale);
		if (view >= 3)
		{
			for (unsigned i = 0; i < 24; ++i)
			{
				const float cx = 28.0f + (i / 8) * 216.0f, cy = 110.0f + (i % 8) * 50.0f;
				draw->AddRectFilled(ImVec2(x+cx*scale,y+cy*scale),ImVec2(x+(cx+208)*scale,y+(cy+44)*scale),IM_COL32(29,32,38,255),8*scale);
				text(cx+10, cy+3, buttons[i], 17);
				text(cx+10, cy+23, mapped[i] >= 0 && mapped[i] < 24 ? physical[mapped[i]] : "-", 16, accent);
			}
		}
		else
		{
			text(560, 26+29, progress.c_str(), 20, accent);
			const unsigned now = std::min(step, 23u);
			text(60, 170, tr("PS2 button","Botão do PS2","Botón de PS2"), 18, muted);
			text(60, 200, buttons[now], 44);
			text(60, 290, (mapping & (1u<<13)) ? tr("Use one input at a time.","Use uma entrada por vez.","Usa un botón a la vez.") :
				(mapping & (1u<<12)) ? tr("Already used. Try another.","Botão já usado. Tente outro.","Botón ya usado. Prueba otro.") :
				view == 1 ? tr("Press the button you want","Pressione o botão que você quer","Pulsa el botón que quieras") :
				view == 2 ? tr("Recorded. Release it","Registrado. Solte o botão","Registrado. Suelta el botón") :
				tr("Release all buttons","Solte os botões","Suelta los botones"), 24, accent);
			if (last < 24)
				text(60, 330, physical[last], 30);
			if (step == 0)
				text(60, 400, tr("The controller that presses first is the one being mapped.","O controle que apertar primeiro é o que será mapeado.","El mando que pulse primero es el que se asigna."), 18, muted);
		}
		draw->AddLine(ImVec2(x+24*scale,y+530*scale),ImVec2(x+676*scale,y+530*scale),IM_COL32(63,70,82,255),scale);
		text(28, 537, view >= 3 ? tr("A Save    X Redo last    B Discard","A Salvar    X Refazer o último    B Descartar","A Guardar    X Repetir el último    B Descartar") :
			tr("Menu + View Cancel","Menu + View Cancelar","Menu + View Cancelar"), 17, muted);
		return;
	}
	const u32 states_view = s_embedded_states_view.load(std::memory_order_acquire);
	if (states_view & 1u)
	{
		const u32 accent = IM_COL32(139,216,232,255), muted = IM_COL32(173,184,198,255), bright = IM_COL32(245,245,247,255);
		const unsigned list = (states_view >> 1) & 3u, chosen = (states_view >> 3) & 31u;
		const unsigned count = list == 0 ? 11u : 10u, base = list == 0 ? 0u : list == 1 ? 1u : 11u;
		const auto name = [&](unsigned id) -> std::string {
			return id == 0 ? std::string(tr("Saved on exit","Salvo ao sair","Guardado al salir")) : fmt::format("Slot {}", id > 10 ? id - 10 : id);
		};
		const auto picture = [&](const EmbeddedState& state, float px, float py, float w, float h) {
			const ImVec2 from(x+px*scale,y+py*scale), to(x+(px+w)*scale,y+(py+h)*scale);
			draw->AddRectFilled(from,to,IM_COL32(10,11,13,255),4*scale);
			if (state.picture)
				draw->AddImage(reinterpret_cast<ImTextureID>(state.picture->GetNativeHandle()),from,to);
		};
		text(28, 55, list == 1 ? tr("Save state: choose where","Salvar estado: escolha onde","Guardar estado: elige dónde") :
			list == 2 ? tr("Load the previous version of a slot","Carregar a versão anterior de um slot","Cargar la versión anterior de un slot") :
			tr("Load state: choose which","Carregar estado: escolha qual","Cargar estado: elige cuál"), 20, muted);
		const unsigned first = chosen < 5 ? 0u : std::min(chosen - 4u, count - 6u);
		for (unsigned i = first; i < std::min(first + 6u, count); ++i)
		{
			const EmbeddedState& state = s_embedded_states[base + i];
			const float dy = 92.0f + (i - first) * 63.0f;
			const ImVec2 from(x+20*scale,y+dy*scale), to(x+680*scale,y+(dy+57)*scale);
			draw->AddRectFilled(from,to,i==chosen?IM_COL32(48,58,70,255):IM_COL32(29,32,38,255),10*scale);
			if (i == chosen)
				draw->AddRect(from,to,IM_COL32(139,216,232,220),10*scale);
			picture(state, 30, dy + 4.5f, 64, 48);
			text(110, dy + 7, name(base + i).c_str(), 21, state.used ? bright : muted);
			text(110, dy + 33, state.used ? state.when.c_str() : tr("Empty","Vazio","Vacío"), 16, muted);
		}
		// The chosen one large enough to recognize, beside the list.
		const EmbeddedState& state = s_embedded_states[std::min<size_t>(base + chosen, s_embedded_states.size() - 1)];
		draw->AddRectFilled(ImVec2(x+716*scale,y+92*scale),ImVec2(x+1184*scale,y+512*scale),IM_COL32(19,21,24,250),16*scale);
		draw->AddRect(ImVec2(x+716*scale,y+92*scale),ImVec2(x+1184*scale,y+512*scale),IM_COL32(63,70,82,255),16*scale);
		picture(state, 730, 106, 440, 330);
		text(730, 448, name(base + chosen).c_str(), 24);
		text(730, 480, state.used ? state.when.c_str() : tr("Empty","Vazio","Vacío"), 18, muted);
		const std::string reason = notice == 3 ? ImGuiManager::EmbeddedMenuError() : std::string();
		const char* message = (states_view & (1u<<8)) ?
			(list == 1 ? tr("Press A again to overwrite it","Pressione A de novo para salvar por cima","Pulsa A otra vez para sobrescribir") :
				tr("Press A again. Progress not saved is lost","Pressione A de novo. O que não foi salvo se perde","Pulsa A otra vez. Lo no guardado se pierde")) :
			(states_view & (1u<<9)) ? tr("This slot is empty","Este slot está vazio","Este slot está vacío") :
			reason.empty() ? notices[notice] : reason.c_str();
		draw->PushClipRect(ImVec2(x+20*scale,y+470*scale),ImVec2(x+680*scale,y+528*scale),true);
		draw->AddText(s_standard_font, 17*scale, ImVec2(x+28*scale,y+478*scale), accent, message, nullptr, 644*scale);
		draw->PopClipRect();
		draw->AddLine(ImVec2(x+24*scale,y+530*scale),ImVec2(x+676*scale,y+530*scale),IM_COL32(63,70,82,255),scale);
		text(28, 537, list == 1 ? tr("A Save here    B Back    D-pad Navigate","A Salvar aqui    B Voltar    Direcional Navegar","A Guardar aquí    B Volver    Cruceta Navegar") :
			tr("A Load    B Back    D-pad Navigate","A Carregar    B Voltar    Direcional Navegar","A Cargar    B Volver    Cruceta Navegar"), 17, muted);
		return;
	}
	text(28, 55, quick||(!detail&&category==2)?tr("Settings", "Configurações", "Configuración"):tr("Pause menu", "Menu de pausa", "Menú de pausa"), 20, IM_COL32(173,184,198,255));
	text(500, 26, "PlayStation 2", 19, IM_COL32(139,216,232,255));
	if (quick)
	{
		const unsigned bank = (snapshot >> 17) & 3u;
		const unsigned count = bank == 1 ? 16u : 12u;
		const auto label = [&](unsigned id) -> const char* {
			switch(id) {
			case 1: return tr("Volume", "Volume", "Volumen");
		case 2: return tr("Fast-forward volume", "Volume no avanço", "Volumen rápido");
		case 3: return tr("Mute", "Silenciar", "Silenciar");
		case 4: return tr("Normal speed", "Velocidade normal", "Velocidad normal");
		case 5: return tr("Fast-forward speed", "Velocidade do avanço", "Velocidad rápida");
		case 6: return tr("Slow-motion speed", "Velocidade lenta", "Velocidad lenta");
		case 7: return tr("Sync to display", "Sincronizar com tela", "Sincronizar pantalla");
		case 8: return tr("VSync timing", "Temporização VSync", "Temporización VSync");
		case 9: return tr("Widescreen patches", "Patches widescreen", "Parches panorámicos");
		case 10: return tr("No-interlace patches", "Patches sem entrelaçamento", "Parches sin entrelazado");
		case 11: return tr("Cheats", "Trapaças", "Trucos");
		case 17: return tr("Internal resolution", "Resolução interna", "Resolución interna");
		case 18: return tr("Aspect ratio", "Proporção de tela", "Relación de aspecto");
		case 19: return tr("VSync", "VSync", "VSync");
		case 20: return tr("Texture filtering", "Filtro de texturas", "Filtro de texturas");
		case 21: return tr("Display filtering", "Filtro de tela", "Filtro de pantalla");
		case 22: return tr("Deinterlacing", "Desentrelaçamento", "Desentrelazado");
		case 23: return tr("Anisotropic filtering", "Filtro anisotrópico", "Filtro anisotrópico");
		case 24: return tr("Blending accuracy", "Precisão de mistura", "Precisión de mezcla");
		case 25: return tr("Texture preload", "Pré-carregar texturas", "Precargar texturas");
		case 26: return tr("FXAA", "FXAA", "FXAA");
		case 27: return tr("Integer scaling", "Escala inteira", "Escala entera");
		case 28: return tr("Anti-blur", "Reduzir borrão", "Reducir desenfoque");
		case 29: return tr("Skip duplicate frames", "Pular quadros duplicados", "Omitir cuadros duplicados");
		case 30: return tr("CAS sharpening", "Nitidez CAS", "Nitidez CAS");
		case 31: return tr("CAS strength", "Intensidade CAS", "Intensidad CAS");
		case 33: return tr("FPS", "FPS", "FPS");
		case 34: return tr("Speed", "Velocidade", "Velocidad");
		case 35: return tr("VPS", "VPS", "VPS");
		case 36: return tr("Resolution", "Resolução", "Resolución");
		case 37: return tr("CPU", "CPU", "CPU");
		case 38: return tr("GPU", "GPU", "GPU");
		case 39: return tr("Indicators", "Indicadores", "Indicadores");
		case 40: return tr("Frame times", "Tempo dos quadros", "Tiempo de cuadros");
		case 41: return tr("Version", "Versão", "Versión");
		case 42: return tr("Hardware info", "Informações do hardware", "Información de hardware");
		case 43: return tr("Controller inputs", "Comandos do controle", "Entradas del mando");
			default: return tr("Back","Voltar","Volver");
			}
		};
		const auto value_text = [&](unsigned id, int value) -> std::string {
			switch(id) {
			case 3: case 7: case 8: case 9: case 10: case 11: case 19: case 26: case 27: case 28: case 29: case 33: case 34: case 35: case 36: case 37: case 38: case 39: case 40: case 41: case 42: case 43: return value ? tr("On", "Ativado", "Activado") : tr("Off", "Desativado", "Desactivado");
		case 1: case 2: return fmt::format("{}%", value);
		case 4: case 5: case 6: return fmt::format("{}%", value);
		case 17: return value>0 ? fmt::format("{}x", value) : tr("Unavailable","Indisponível","No disponible");
		case 18: { const char* v[]={tr("Stretch","Esticar","Estirar"),tr("Original","Original","Original"),"4:3","16:9","10:7",tr("Auto (display)","Auto (tela)","Auto (pantalla)")}; return value>=0 && value<6 ? v[value] : "?"; }
		case 20: { const char* v[]={"Nearest","Forced","PS2","Forced / sprites"}; return value>=0 && value<4 ? v[value] : "?"; }
		case 21: { const char* v[]={tr("Off","Desativado","Desactivado"),tr("Smooth","Suave","Suave"),tr("Sharp","Nítido","Nítido")}; return value>=0 && value<3 ? v[value] : "?"; }
		case 22: { const char* v[]={"Auto","Off","Weave TFF","Weave BFF","Bob TFF","Bob BFF","Blend TFF","Blend BFF","Adaptive TFF","Adaptive BFF"}; return value>=0 && value<10 ? v[value] : "?"; }
		case 23: return value ? fmt::format("{}x",value) : tr("Off","Desativado","Desactivado");
		case 24: { const char* v[]={"Minimum","Basic","Medium","High","Full","Maximum"}; return value>=0 && value<6 ? v[value] : "?"; }
		case 25: { const char* v[]={tr("Off","Desativado","Desactivado"),tr("Partial","Parcial","Parcial"),tr("Full","Completo","Completo")}; return value>=0 && value<3 ? v[value] : "?"; }
		case 30: { const char* v[]={tr("Off","Desativado","Desactivado"),tr("Sharpen","Nitidez","Nitidez"),tr("Sharpen + resize","Nitidez + escala","Nitidez + escala")}; return value>=0 && value<3 ? v[value] : "?"; }
		case 31: return fmt::format("{}%",value);
			default: return {};
			}
		};
		std::vector<int> values;
		{ std::lock_guard lock(s_embedded_menu_values_mutex); values = s_embedded_menu_values; }
		const char* banks[]={tr("General","Geral","General"),tr("Graphics","Gráficos","Gráficos"),"OSD"};
		for(unsigned k=0;k<3;++k){
			const float bx=24.0f+k*217.0f;
			draw->AddRectFilled(ImVec2(x+bx*scale,y+94*scale),ImVec2(x+(bx+208)*scale,y+132*scale),
				k==bank?IM_COL32(48,58,70,255):IM_COL32(29,32,38,255),9*scale);
			text(bx+16,103,banks[k],18,k==bank?IM_COL32(139,216,232,255):IM_COL32(173,184,198,255));
		}
		const unsigned first = selected < 6 ? 0 : std::min(selected-5, count-6);
		for(unsigned i=first;i<std::min(first+6,count);++i)
		{
			const unsigned id=bank*16+i;
			const float row_y=148.0f+(i-first)*54.0f;
			row(row_y,i==selected);
			draw->PushClipRect(ImVec2(x+40*scale,y+row_y*scale),ImVec2(x+442*scale,y+(row_y+48)*scale),true);
			text(42,row_y+12,i?label(id):tr("Back","Voltar","Volver"),20);
			draw->PopClipRect();
			if(i && id<values.size()) {
				const auto v=value_text(id,values[id]);
				draw->PushClipRect(ImVec2(x+466*scale,y+row_y*scale),ImVec2(x+650*scale,y+(row_y+48)*scale),true);
				text(470,row_y+13,v.c_str(),19,i==selected?IM_COL32(139,216,232,255):IM_COL32(205,210,220,255));
				draw->PopClipRect();
				if(i==selected){text(446,row_y+13,"<",18,IM_COL32(139,216,232,255));text(658,row_y+13,">",18,IM_COL32(139,216,232,255));}
			}
		}
	}
	else if(detail==1)
	{
		std::vector<std::string> details;
		{ std::lock_guard lock(s_embedded_menu_values_mutex); details=s_embedded_game_details; }
		const unsigned offset=(snapshot>>17)&32767u;
		const unsigned start=std::min(offset, details.size()>6 ? static_cast<unsigned>(details.size()-6) : 0u);
		draw->PushClipRect(ImVec2(x+20*scale,y+105*scale),ImVec2(x+680*scale,y+475*scale),true);
		for(unsigned i=start;i<details.size() && i<start+6;++i)text(28,120+(i-start)*50.0f,details[i].c_str(),20);
		draw->PopClipRect();
	}
	else if(detail)
	{
		text(24,90,tr("This page is not available in this core revision.","Esta página ainda não está disponível no motor.","Esta página no está disponible en este motor."),20);
	}
	else if (category < 6)
	{
		for (unsigned i = 0; i < lengths[category]; ++i)
		{
			const unsigned id = groups[category][i];
			const float row_y = 112.0f + i * (lengths[category] > 6 ? 52.0f : 60.0f);
			row(row_y,id==selected);
			const char* label=category==0?categories[i]:labels[id];
			// What each group holds, so saving a state or resetting is found without opening them all.
			const char* contents[]={"",tr("States, backup, memory cards","Estados, backup, memory cards","Estados, copia, tarjetas"),
				tr("Controllers, graphics, audio","Controles, gráficos, áudio","Mandos, gráficos, audio"),
				tr("Name, serial, version","Nome, serial, versão","Nombre, serial, versión"),
				tr("Reset, change or eject disc","Reiniciar, trocar ou ejetar disco","Reiniciar, cambiar o expulsar disco"),
				tr("With or without a state","Com ou sem salvar estado","Con o sin guardar estado")};
			if(category==0)text(326,row_y+14,contents[i],18,IM_COL32(173,184,198,255));
			if(category==2){
				if(id==11)label=tr("Graphics","Gráficos","Gráficos");
				else if(id==1)label=tr("Audio and emulation","Áudio e emulação","Audio y emulación");
				else if(id==2)label=tr("Performance indicators","Indicadores de desempenho","Indicadores de rendimiento");
			}
			text(42,row_y+11,label,22);
			if((category==0&&id!=0)||(category==1&&id!=9)||(category==2&&(id==11||id==1||id==2||id==14||id==15)))
				text(650,row_y+12,">",20,id==selected?IM_COL32(139,216,232,255):IM_COL32(173,184,198,255));
		}
	}
	text(28, 478, notices[notice], 17, IM_COL32(220, 225, 235, 255));
	if(quick)
		text(28, 505,tr("Changes are kept for this game","As mudanças ficam salvas para este jogo","Los cambios quedan guardados para este juego"),16,IM_COL32(139,216,232,255));
	draw->AddLine(ImVec2(x+24*scale,y+530*scale),ImVec2(x+676*scale,y+530*scale),IM_COL32(63,70,82,255),scale);
	text(28, 537, quick?tr("LB/RB Tabs    Left/Right Adjust    B Back","LB/RB Abas    Esquerda/Direita Ajustar    B Voltar","LB/RB Pestañas    Izq./Der. Ajustar    B Volver"):
		tr("A Select    B Back    D-pad Navigate","A Selecionar    B Voltar    Direcional Navegar","A Seleccionar    B Volver    Cruceta Navegar"),17,IM_COL32(173,184,198,255));
}
#endif

void ImGuiManager::RenderOSD()
{
	// acquire for IO.MousePos.
	std::atomic_thread_fence(std::memory_order_acquire);

	const Common::Timer::Value current_time = Common::Timer::GetCurrentValue();
	AcquirePendingOSDMessages(current_time);

	if (!FullscreenUI::HasActiveWindow())
	{
		// Don't draw OSD when we're just running big picture.
		if (VMManager::HasValidVM())
			RenderOverlays();

		DrawOSDMessages(current_time);
	}

	#ifdef WINRT_XBOX
	DrawEmbeddedMenu();
	#endif
	// Cursors are always last.
	DrawSoftwareCursors();
}

float ImGuiManager::GetGlobalScale()
{
	return s_global_scale;
}

ImFont* ImGuiManager::GetStandardFont()
{
	return s_standard_font;
}

ImFont* ImGuiManager::GetFixedFont()
{
	return s_fixed_font;
}

ImFont* ImGuiManager::GetOSDFont()
{
	return s_osd_font;
}

float ImGuiManager::GetFontSizeStandard()
{
	return std::ceil(12.0f * s_global_scale);
}

float ImGuiManager::GetFontSizeMedium()
{
	return ImGuiFullscreen::LayoutScale(ImGuiFullscreen::LAYOUT_MEDIUM_FONT_SIZE);
}

float ImGuiManager::GetFontSizeLarge()
{
	return ImGuiFullscreen::LayoutScale(ImGuiFullscreen::LAYOUT_LARGE_FONT_SIZE);
}

bool ImGuiManager::WantsTextInput()
{
	return s_imgui_wants_text.load(std::memory_order_acquire);
}

bool ImGuiManager::WantsMouseInput()
{
	return s_imgui_wants_mouse.load(std::memory_order_acquire);
}

void ImGuiManager::AddTextInput(std::string str)
{
	if (!s_imgui_wants_text.load(std::memory_order_acquire))
		return;

	// Has to go through the CPU -> GS thread :(
	Host::RunOnCPUThread([str = std::move(str)]() {
		MTGS::RunOnGSThread([str = std::move(str)]() {
			if (!ImGui::GetCurrentContext())
				return;

			ImGui::GetIO().AddInputCharactersUTF8(str.c_str());
		});
	});
}

void ImGuiManager::UpdateMousePosition(float x, float y)
{
	if (!ImGui::GetCurrentContext())
		return;

	ImGui::GetIO().MousePos = ImVec2(x, y);
	std::atomic_thread_fence(std::memory_order_release);
}

bool ImGuiManager::ProcessPointerButtonEvent(InputBindingKey key, float value)
{
	if (!ImGui::GetCurrentContext() || key.data >= std::size(ImGui::GetIO().MouseDown))
		return false;

	// still update state anyway
	MTGS::RunOnGSThread([button = key.data, down = (value != 0.0f)]() { ImGui::GetIO().AddMouseButtonEvent(button, down); });

	return s_imgui_wants_mouse.load(std::memory_order_acquire);
}

bool ImGuiManager::ProcessPointerAxisEvent(InputBindingKey key, float value)
{
	if (!ImGui::GetCurrentContext() || value == 0.0f || key.data < static_cast<u32>(InputPointerAxis::WheelX))
		return false;

	// still update state anyway
	const bool horizontal = (key.data == static_cast<u32>(InputPointerAxis::WheelX));
	MTGS::RunOnGSThread([wheel_x = horizontal ? value : 0.0f, wheel_y = horizontal ? 0.0f : value]() {
		ImGui::GetIO().AddMouseWheelEvent(wheel_x, wheel_y);
	});

	return s_imgui_wants_mouse.load(std::memory_order_acquire);
}

static ImGuiKey GetModifierForKey(ImGuiKey key)
{
	static constexpr std::pair<ImGuiKey, ImGuiKey> modifier_map[] = {
		{ImGuiKey_LeftCtrl, ImGuiMod_Ctrl},
		{ImGuiKey_RightCtrl, ImGuiMod_Ctrl},
		{ImGuiKey_LeftShift, ImGuiMod_Shift},
		{ImGuiKey_RightShift, ImGuiMod_Shift},
		{ImGuiKey_LeftAlt, ImGuiMod_Alt},
		{ImGuiKey_RightAlt, ImGuiMod_Alt},
		{ImGuiKey_LeftSuper, ImGuiMod_Super},
		{ImGuiKey_RightSuper, ImGuiMod_Super},
	};

	for (const auto& [k, mod] : modifier_map)
	{
		if (key == k)
			return mod;
	}

	return ImGuiKey_None;
}

bool ImGuiManager::ProcessHostKeyEvent(InputBindingKey key, float value)
{
	if (!ImGui::GetCurrentContext())
		return false;

	const auto iter = s_imgui_key_map.find(key.data);
	if (iter == s_imgui_key_map.end())
		return false;

	// still update state anyway
	MTGS::RunOnGSThread([imkey = iter->second, down = (value != 0.0f)]() {
		ImGuiIO& io = ImGui::GetIO();
		io.AddKeyEvent(imkey, down);

		if (const ImGuiKey mod = GetModifierForKey(imkey); mod != ImGuiKey_None)
			io.AddKeyEvent(mod, down);
	});

	return s_imgui_wants_keyboard.load(std::memory_order_acquire);
}

bool ImGuiManager::ProcessGenericInputEvent(GenericInputBinding key, InputLayout layout, float value, u32 controller_id)
{
	static constexpr ImGuiKey key_map[] = {
		ImGuiKey_None, // Unknown,
		ImGuiKey_GamepadDpadUp, // DPadUp
		ImGuiKey_GamepadDpadRight, // DPadRight
		ImGuiKey_GamepadDpadLeft, // DPadLeft
		ImGuiKey_GamepadDpadDown, // DPadDown
		ImGuiKey_GamepadDpadUp, // LeftStickUp
		ImGuiKey_GamepadDpadRight, // LeftStickRight
		ImGuiKey_GamepadDpadDown, // LeftStickDown
		ImGuiKey_GamepadDpadLeft, // LeftStickLeft
		ImGuiKey_GamepadL3, // L3
		ImGuiKey_GamepadDpadUp, // RightStickUp
		ImGuiKey_GamepadDpadRight, // RightStickRight
		ImGuiKey_GamepadDpadDown, // RightStickDown
		ImGuiKey_GamepadDpadLeft, // RightStickLeft
		ImGuiKey_GamepadR3, // R3
		ImGuiKey_GamepadFaceUp, // Triangle
		ImGuiKey_GamepadFaceRight, // Circle
		ImGuiKey_GamepadFaceDown, // Cross
		ImGuiKey_GamepadFaceLeft, // Square
		ImGuiKey_GamepadBack, // Select
		ImGuiKey_GamepadStart, // Start
		ImGuiKey_None, // System
		ImGuiKey_GamepadL1, // L1
		ImGuiKey_GamepadL2, // L2
		ImGuiKey_GamepadR1, // R1
		ImGuiKey_GamepadL2, // R2
	};

	if (!ImGui::GetCurrentContext())
		return false;

	if (static_cast<u32>(key) >= std::size(key_map) || key_map[static_cast<u32>(key)] == ImGuiKey_None)
		return false;

	// Ignore diagonal D-pad input — neither direction fires when both axes are held simultaneously.
	const bool is_dpad_h = (key == GenericInputBinding::DPadLeft || key == GenericInputBinding::DPadRight);
	const bool is_dpad_v = (key == GenericInputBinding::DPadUp || key == GenericInputBinding::DPadDown);
	if (is_dpad_h || is_dpad_v)
	{
		ControllerNavState& nav = s_controller_nav_states[controller_id];
		if (is_dpad_h)
			nav.dpad_h_held = (value > 0.0f);
		else
			nav.dpad_v_held = (value > 0.0f);

		if (nav.dpad_h_held && nav.dpad_v_held)
			return false;
	}

	MTGS::RunOnGSThread(
		[key = key_map[static_cast<u32>(key)], value, layout]() mutable {
			if (s_gamepad_swap_noth_west)
			{
				if (key == ImGuiKey_GamepadFaceUp)
					key = ImGuiKey_GamepadFaceLeft;
				else if (key == ImGuiKey_GamepadFaceLeft)
					key = ImGuiKey_GamepadFaceUp;
			}

			ImGuiFullscreen::ReportGamepadLayout(layout);
			ImGui::GetIO().AddKeyAnalogEvent(key, (value > 0.0f), value);
		});

	return s_imgui_wants_keyboard.load(std::memory_order_acquire);
}

void ImGuiManager::ProcessGenericAxisEvent(GenericInputBinding negative_key, GenericInputBinding positive_key, InputLayout layout, float value, u32 controller_id)
{
	// Hysteresis prevents wobble: activate at 0.5, release at 0.2.
	static constexpr float ACTIVATE_THRESHOLD = 0.5f;
	static constexpr float RELEASE_THRESHOLD = 0.2f;

	// Ignore diagonal input and track binary state per direction to suppress duplicate events.
	using AxisState = ControllerNavState::AxisState;
	ControllerNavState& nav = s_controller_nav_states[controller_id];

	AxisState* state = nullptr;
	bool is_x_axis = false;
	if (negative_key == GenericInputBinding::LeftStickLeft)
	{
		state = &nav.left_stick;
		state->x = value;
		is_x_axis = true;
	}
	else if (negative_key == GenericInputBinding::LeftStickUp)
	{
		state = &nav.left_stick;
		state->y = value;
		is_x_axis = false;
	}
	else if (negative_key == GenericInputBinding::RightStickLeft)
	{
		state = &nav.right_stick;
		state->x = value;
		is_x_axis = true;
	}
	else if (negative_key == GenericInputBinding::RightStickUp)
	{
		state = &nav.right_stick;
		state->y = value;
		is_x_axis = false;
	}

	float suppressed_value = value;
	if (state)
	{
		const float other = is_x_axis ? state->y : state->x;
		if (std::abs(other) > std::abs(value))
			suppressed_value = 0.0f;
	}

	// Treat as binary like the D-pad: either fully pressed or released, with a deadzone.
	bool* neg_active_ptr = state ? (is_x_axis ? &state->x_neg_active : &state->y_neg_active) : nullptr;
	bool* pos_active_ptr = state ? (is_x_axis ? &state->x_pos_active : &state->y_pos_active) : nullptr;

	if (negative_key != GenericInputBinding::Unknown)
	{
		const bool currently_active = neg_active_ptr ? *neg_active_ptr : false;
		const float threshold = currently_active ? RELEASE_THRESHOLD : ACTIVATE_THRESHOLD;
		const bool active = suppressed_value < -threshold;
		if (!neg_active_ptr || active != currently_active)
		{
			if (neg_active_ptr)
				*neg_active_ptr = active;
			ProcessGenericInputEvent(negative_key, layout, active ? 1.0f : 0.0f, controller_id);
		}
	}
	if (positive_key != GenericInputBinding::Unknown)
	{
		const bool currently_active = pos_active_ptr ? *pos_active_ptr : false;
		const float threshold = currently_active ? RELEASE_THRESHOLD : ACTIVATE_THRESHOLD;
		const bool active = suppressed_value > threshold;
		if (!pos_active_ptr || active != currently_active)
		{
			if (pos_active_ptr)
				*pos_active_ptr = active;
			ProcessGenericInputEvent(positive_key, layout, active ? 1.0f : 0.0f, controller_id);
		}
	}
}

void ImGuiManager::SwapGamepadNorthWest(bool value)
{
	s_gamepad_swap_noth_west = value;
}

bool ImGuiManager::IsGamepadNorthWestSwapped()
{
	return s_gamepad_swap_noth_west;
}

void ImGuiManager::CreateSoftwareCursorTextures()
{
	for (u32 i = 0; i < InputManager::MAX_POINTER_DEVICES; i++)
	{
		if (!s_software_cursors[i].image_path.empty())
			UpdateSoftwareCursorTexture(i);
	}
}

void ImGuiManager::DestroySoftwareCursorTextures()
{
	for (u32 i = 0; i < InputManager::MAX_POINTER_DEVICES; i++)
	{
		s_software_cursors[i].texture.reset();
	}
}

void ImGuiManager::UpdateSoftwareCursorTexture(u32 index)
{
	SoftwareCursor& sc = s_software_cursors[index];
	if (sc.image_path.empty())
	{
		sc.texture.reset();
		return;
	}

	RGBA8Image image;
	if (!image.LoadFromFile(sc.image_path.c_str()))
	{
		Console.Error("Failed to load software cursor %u image '%s'", index, sc.image_path.c_str());
		return;
	}
	sc.texture = std::unique_ptr<GSTexture>(g_gs_device->CreateTexture(image.GetWidth(), image.GetHeight(), 1, GSTexture::Format::Color));
	if (!sc.texture)
	{
		Console.Error(
			"Failed to upload %ux%u software cursor %u image '%s'", image.GetWidth(), image.GetHeight(), index, sc.image_path.c_str());
		return;
	}
	sc.texture->Update(GSVector4i(0, 0, image.GetWidth(), image.GetHeight()), image.GetPixels(), image.GetPitch(), 0);

	sc.extent_x = std::ceil(static_cast<float>(image.GetWidth()) * sc.scale * s_global_scale) / 2.0f;
	sc.extent_y = std::ceil(static_cast<float>(image.GetHeight()) * sc.scale * s_global_scale) / 2.0f;
}

void ImGuiManager::DrawSoftwareCursor(const SoftwareCursor& sc, const std::pair<float, float>& pos)
{
	if (!sc.texture)
		return;

	const ImVec2 min(pos.first - sc.extent_x, pos.second - sc.extent_y);
	const ImVec2 max(pos.first + sc.extent_x, pos.second + sc.extent_y);

	ImDrawList* dl = ImGui::GetForegroundDrawList();

	dl->AddImage(
		reinterpret_cast<ImTextureID>(sc.texture.get()->GetNativeHandle()), min, max, ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f), sc.color);
}

void ImGuiManager::DrawSoftwareCursors()
{
	// This one's okay to race, worst that happens is we render the wrong number of cursors for a frame.
	const u32 pointer_count = InputManager::MAX_POINTER_DEVICES;
	for (u32 i = 0; i < pointer_count; i++)
		DrawSoftwareCursor(s_software_cursors[i], InputManager::GetPointerAbsolutePosition(i));

	for (u32 i = InputManager::MAX_POINTER_DEVICES; i < InputManager::MAX_SOFTWARE_CURSORS; i++)
		DrawSoftwareCursor(s_software_cursors[i], s_software_cursors[i].pos);
}

void ImGuiManager::SetSoftwareCursor(u32 index, std::string image_path, float image_scale, u32 multiply_color)
{
	MTGS::RunOnGSThread([index, image_path = std::move(image_path), image_scale, multiply_color]() {
		pxAssert(index < std::size(s_software_cursors));
		SoftwareCursor& sc = s_software_cursors[index];
		sc.color = multiply_color | 0xFF000000;
		if (sc.image_path == image_path && sc.scale == image_scale)
			return;

		const bool is_hiding_or_showing = (image_path.empty() != sc.image_path.empty());
		sc.image_path = std::move(image_path);
		sc.scale = image_scale;
		if (MTGS::IsOpen())
			UpdateSoftwareCursorTexture(index);

		// Hide the system cursor when we activate a software cursor.
		if (is_hiding_or_showing && index == 0)
			Host::RunOnCPUThread(&InputManager::UpdateHostMouseMode);
	});
}

bool ImGuiManager::HasSoftwareCursor(u32 index)
{
	return (index < s_software_cursors.size() && !s_software_cursors[index].image_path.empty());
}

void ImGuiManager::ClearSoftwareCursor(u32 index)
{
	SetSoftwareCursor(index, std::string(), 0.0f, 0);
}

void ImGuiManager::SetSoftwareCursorPosition(u32 index, float pos_x, float pos_y)
{
	pxAssert(index < InputManager::MAX_SOFTWARE_CURSORS);
	SoftwareCursor& sc = s_software_cursors[index];
	sc.pos.first = pos_x;
	sc.pos.second = pos_y;
}

std::string ImGuiManager::StripIconCharacters(std::string_view str)
{
	std::string result;
	result.reserve(str.length());

	for (size_t offset = 0; offset < str.length();)
	{
		char32_t utf;
		offset += StringUtil::DecodeUTF8(str, offset, &utf);

		// icon if outside BMP/SMP/TIP, or inside private use area
		if (utf > 0x32FFF || (utf >= 0xE000 && utf <= 0xF8FF))
			continue;

		StringUtil::EncodeAndAppendUTF8(result, utf);
	}

	StringUtil::StripWhitespace(&result);

	return result;
}
