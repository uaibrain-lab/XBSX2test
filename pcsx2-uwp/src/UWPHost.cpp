// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "pcsx2/PrecompiledHeader.h"

#include "UWPHost.h"
#include "UWPUtils.h"
#include "UWPKeyboard.h"

#include "pcsx2/Achievements.h"
#include "pcsx2/GameList.h"
#include "pcsx2/GSDumpReplayer.h"
#include "pcsx2/INISettingsInterface.h"
#include "pcsx2/ImGui/FullscreenUI.h"
#include "pcsx2/ImGui/ImGuiFullscreen.h"
#include "pcsx2/ImGui/ImGuiManager.h"
#include "pcsx2/Input/InputManager.h"
#include "pcsx2/MTGS.h"
#include "pcsx2/SIO/Sio.h"
#include "pcsx2/SIO/Pad/Pad.h"
#include "pcsx2/VMManager.h"
#include "pcsx2/Host/AudioStream.h"
#include "pcsx2/USB/USB.h"
#include "pcsx2/USB/deviceproxy.h"
#include <charconv>
#include "pcsx2/ps2/BiosTools.h"
#include "pcsx2/SIO/Memcard/MemoryCardFile.h"

#include "common/CrashHandler.h"
#include "common/Error.h"
#include "common/FileSystem.h"
#include "common/Path.h"
#include "common/ProgressCallback.h"
#include "common/Threading.h"
#include "common/WindowInfo.h"

#include <roapi.h>
#include <gamingdeviceinformation.h>
#include <winrt/Windows.ApplicationModel.DataTransfer.h>
#include <winrt/Windows.Devices.Input.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Graphics.Display.Core.h>
#include <winrt/Windows.Graphics.Display.h>
#include <winrt/Windows.System.h>
#include <winrt/Windows.System.Threading.h>
#include <winrt/Windows.UI.Core.h>
#include <winrt/Windows.UI.Popups.h>
#include <winrt/Windows.UI.ViewManagement.Core.h>
#include <winrt/Windows.UI.ViewManagement.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <future>
#include <initializer_list>
#include <array>
#include <tuple>
#include <cstdio>
#include <windows.ui.xaml.media.dxinterop.h>
#include <dxgi1_2.h>

// clang-format off
namespace DataTransfer 	  = winrt::Windows::ApplicationModel::DataTransfer;
namespace DeviceInput 	  = winrt::Windows::Devices::Input;
namespace Display 		  = winrt::Windows::Graphics::Display;
namespace SystemThreading = winrt::Windows::System::Threading;
namespace CoreUI 		  = winrt::Windows::UI::Core;
namespace Popups 		  = winrt::Windows::UI::Popups;
namespace ViewManagement  = winrt::Windows::UI::ViewManagement;
// clang-format on

EmuThread* g_emu_thread = nullptr;
struct ShutdownRequest;
thread_local EmuThread* EmuThread::s_current_thread = nullptr;

//////////////////////////////////////////////////////////////////////////
// Local function declarations
//////////////////////////////////////////////////////////////////////////

namespace UWPHost
{
	static std::shared_ptr<EmuThread> GetEmuThread();
	static void RefreshGameList(bool invalidate_cache);
	static void CancelGameListRefresh();
	static void EnableGameListRefresh(bool enabled = true);
	static void PollGameListRefresh();
	static void SetFullscreen(bool fullscreen);
	static void ResizeDisplayWindow(s32 width, s32 height);
	static void RequestShutdown(bool allow_confirm, bool allow_save_state, bool default_save_state, bool exit_application);
	static void ConfirmShutdown(const std::shared_ptr<ShutdownRequest>& request);
	static void FinishShutdown(const std::shared_ptr<ShutdownRequest>& request, bool confirmed, bool save_state);
	static void PollSettingsSave();
	static void QueueMessage(std::string_view title, std::string_view message, std::vector<std::string> buttons = {},
		u32 default_index = 0, u32 cancel_index = 0, std::function<void(s32)> callback = {});
	static void DismissMessageDialog(s32 selection);
	static void UpdateMouseMode();
	static void GetMaxOutputResolution(u32* width, u32* height);
	static std::optional<WindowInfo> GetRenderWindowInfo();
	static void InitializeClipboard();
	static void PollClipboard();
	static void StartUITimer();
	static bool ConfirmSettingsReset();
} // namespace UWPHost

//////////////////////////////////////////////////////////////////////////
// Local variable declarations
//////////////////////////////////////////////////////////////////////////

struct ShutdownRequest
{
	std::weak_ptr<EmuThread> thread;
	u64 generation = 0;
	bool was_running = false;
	bool allow_confirm = false;
	bool allow_save_state = false;
	bool default_save_state = false;
	bool exit_application = false;
};

struct MessageDialogRequest
{
	std::string title;
	std::string message;
	std::vector<std::string> buttons;
	u32 default_index = 0;
	u32 cancel_index = 0;
	std::function<void(s32)> callback;
	u64 vm_generation = 0;
};

// Keep the instance alive while concurrent host callbacks finish.
static std::atomic<std::shared_ptr<EmuThread>> s_emu_thread;
static std::atomic_bool s_cpu_thread_initialized = false;

bool UWPHost::IsCPUThreadInitialized()
{
	return s_cpu_thread_initialized.load(std::memory_order_acquire);
}
static std::atomic_bool s_exit_requested = false;

class GameListProgressCallback final : public BaseProgressCallback
{
public:
	void Cancel() { m_cancel_requested.store(true, std::memory_order_release); }
	bool IsCancelled() const override { return m_cancel_requested.load(std::memory_order_acquire); }
	void SetTitle(const char* title) override {}
	void DisplayError(const char* message) override { Console.Error("%s", message); }
	void DisplayWarning(const char* message) override { Console.Warning("%s", message); }
	void DisplayInformation(const char* message) override { Console.WriteLn("%s", message); }
	void DisplayDebugMessage(const char* message) override { DevCon.WriteLn("%s", message); }
	void ModalError(const char* message) override { DisplayError(message); }
	bool ModalConfirmation(const char* message) override { return false; }
	void ModalInformation(const char* message) override { DisplayInformation(message); }

private:
	std::atomic_bool m_cancel_requested = false;
};

static std::mutex s_gamescan_mutex;
static Threading::Thread s_gamescanner_thread;
static std::unique_ptr<GameListProgressCallback> s_gamescan_progress;
static std::atomic_bool s_gamescan_active = false;
static bool s_gamescan_pending = true;
static bool s_gamescan_invalidate_cache = false;
static bool s_gamescan_enabled = true;

static std::atomic<u64> s_vm_generation = 0;
static std::shared_ptr<ShutdownRequest> s_shutdown_request;

static std::unique_ptr<INISettingsInterface> s_base_settings_interface;
static std::unique_ptr<INISettingsInterface> s_secrets_settings_interface;
static bool s_config_initialized = false;
static std::atomic_bool s_settings_save_requested = false;
static std::optional<std::chrono::steady_clock::time_point> s_settings_save_time;

static CoreUI::CoreWindow s_window{nullptr};
// The Hub uses its existing XAML CoreWindow; the emulator paints to a
// SwapChainPanel inside that window. The referenced COM interface is retained.
static winrt::com_ptr<ISwapChainPanelNative> s_hub_xaml_panel;
// Set by the UI thread before the embedded CPU thread starts. The Hub owns
// the library and fullscreen surface; idle engine UI must not take them over.
static std::atomic_bool s_hub_embedded{false};
// Overrides belong to Jadyx profiles, not to the persisted native base INI.
static bool s_jadyx_settings_overlay = false;
static std::atomic<UWPHost::EmbeddedBootState> s_hub_boot_state{UWPHost::EmbeddedBootState::Idle};
static CoreUI::CoreWindow::Activated_revoker s_window_activated;
static CoreUI::CoreWindow::Closed_revoker s_window_closed_event;

UWPHost::EmbeddedBootState UWPHost::GetEmbeddedBootState()
{
    // VMManager publishes Shutdown before its final callbacks/settings cleanup.
    // Only the CPU thread may publish Stopped after the embedded teardown barrier.
    return s_hub_boot_state.load(std::memory_order_acquire);
}
static u32 s_hub_panel_width = 0;
static u32 s_hub_panel_height = 0;
static bool s_hub_keyboard_bound = false;
static winrt::event_token s_hub_key_down_token;
static winrt::event_token s_hub_key_up_token;
static CoreUI::CoreDispatcher s_dispatcher{nullptr};
static SystemThreading::ThreadPoolTimer s_ui_timer{nullptr};
static std::atomic_bool s_ui_wake_pending = false;
static std::mutex s_window_info_mutex;
static WindowInfo s_window_info;
static Display::DisplayInformation s_display_information{nullptr};
static winrt::event_token s_dpi_changed_token;
static bool s_dpi_changed_registered = false;
static ViewManagement::ApplicationView s_application_view{nullptr};
static CoreUI::CoreCursor s_default_cursor{nullptr};
static DeviceInput::MouseDevice s_mouse_device{nullptr};
static winrt::event_token s_mouse_moved_token;
static std::atomic_bool s_relative_mouse_mode = false;
static std::atomic_bool s_fullscreen = false;
static std::atomic_bool s_mouse_lock = false;
static std::atomic_bool s_hide_mouse_cursor = false;
static bool s_requested_relative_mouse_mode = false;
static bool s_requested_hide_cursor = false;
static bool s_cursor_hidden = false;
static std::atomic_bool s_window_active = true;
static std::atomic_bool s_window_closed = false;

static DataTransfer::IClipboardStatics s_clipboard{nullptr};
static winrt::event_token s_clipboard_changed_token;
static bool s_clipboard_changed_registered = false;
static std::atomic_bool s_clipboard_available = false;
static std::atomic_bool s_clipboard_read_requested = false;
static winrt::Windows::Foundation::IAsyncOperation<winrt::hstring> s_clipboard_read{nullptr};
static std::mutex s_clipboard_mutex;
static std::string s_clipboard_cache;

static std::mutex s_message_mutex;
static std::deque<MessageDialogRequest> s_messages;
static Popups::MessageDialog s_active_message{nullptr};
static winrt::Windows::Foundation::IAsyncOperation<Popups::IUICommand> s_message_dialog{nullptr};
static std::vector<Popups::IUICommand> s_message_commands;
static std::function<void(s32)> s_message_callback;
static u64 s_message_vm_generation = 0;


//////////////////////////////////////////////////////////////////////////
// CPU Thread
//////////////////////////////////////////////////////////////////////////

EmuThread::EmuThread() = default;

EmuThread::~EmuThread() = default;

bool EmuThread::start()
{
	if (s_window_closed.load(std::memory_order_acquire))
		return false;
	pxAssertRel(!s_emu_thread.load(std::memory_order_acquire), "Emu thread already started");
	const auto thread = std::make_shared<EmuThread>();
	s_emu_thread.store(thread, std::memory_order_release);
	g_emu_thread = thread.get();
	s_exit_requested.store(false, std::memory_order_release);
	s_cpu_thread_initialized.store(false, std::memory_order_release);
	UWPHost::EnableGameListRefresh(!s_hub_embedded.load(std::memory_order_acquire));
	thread->m_thread.SetStackSize(static_cast<u32>(VMManager::EMU_THREAD_STACK_SIZE));
	thread->m_running.store(true, std::memory_order_release);
	if (thread->m_thread.Start([thread = thread.get()]() {
			s_current_thread = thread;
			thread->run();
			s_current_thread = nullptr;
			thread->m_running.store(false, std::memory_order_release);
		}))
		return true;

	thread->m_cpu_events.Close();
	thread->m_running.store(false, std::memory_order_release);
	g_emu_thread = nullptr;
	s_emu_thread.store(nullptr, std::memory_order_release);
	// Reuse Qt's translation for the startup error title.
	Host::ReportErrorAsync(TRANSLATE_SV("QtHost", "Startup Error"), "Failed to start CPU thread.");
	return false;
}

bool EmuThread::stop()
{
	const std::shared_ptr<EmuThread> thread = UWPHost::GetEmuThread();
	if (!thread)
		return true;
	const bool embedded = s_hub_embedded.load(std::memory_order_acquire);
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
	pxAssertRel(!thread->isOnEmuThread(), "Cannot join the emu thread from itself");
	if (thread->isRunning())
		thread->requestExit();
	else
		thread->m_cpu_events.Close();
	while (thread->isRunning())
	{
		if (embedded && std::chrono::steady_clock::now() >= deadline)
		{
			Console.Error("Embedded PS2: CPU teardown timed out; resources remain owned.");
			return false;
		}
		UWPHost::ProcessPendingEvents();
		if (!thread->isRunning())
			break;
		if (embedded)
		{
			// Do not enter the timer-dependent blocking dispatcher wait in the Hub.
			if (s_dispatcher)
				s_dispatcher.ProcessEvents(CoreUI::CoreProcessEventsOption::ProcessAllIfPresent);
			Threading::Sleep(UWPHost::UI_THREAD_POLLING_INTERVAL);
		}
		else
			UWPHost::ProcessUIEvents();
	}
	if (thread->m_thread.Joinable())
		thread->m_thread.Join();
	g_emu_thread = nullptr;
	s_emu_thread.store(nullptr, std::memory_order_release);
	return true;
}

void EmuThread::stopInThread()
{
	m_shutdown_flag.store(true, std::memory_order_release);
	if (VMManager::HasValidVM())
		VMManager::SetState(VMState::Stopping);
	m_cpu_events.Close();
}

bool EmuThread::startFullscreenUI(bool fullscreen)
{
	if (!isOnEmuThread())
		return m_cpu_events.Queue([this, fullscreen]() { startFullscreenUI(fullscreen); });
	m_reopen_fullscreen_ui.store(false, std::memory_order_release);
	if (m_shutdown_flag.load(std::memory_order_acquire))
		return false;
	if (MTGS::IsOpen())
		return true;

	setFullscreen(fullscreen);
	const bool initialized = ImGuiManager::InitializeFullscreenUI();
	m_run_fullscreen_ui.store(initialized, std::memory_order_release);
	if (initialized && MTGS::WaitForOpen())
		return true;

	m_run_fullscreen_ui.store(false, std::memory_order_release);
	// Reuse Qt's translation for the startup error title.
	Host::ReportErrorAsync(TRANSLATE_SV("QtHost", "Startup Error"), TRANSLATE_SV("VMManager", "Failed to initialize GS."));
	requestExit();
	return false;
}

void EmuThread::stopFullscreenUI()
{
	if (!isOnEmuThread())
	{
		runOnCPUThread([this]() { stopFullscreenUI(); });
		return;
	}
	if (!VMManager::HasValidVM() && MTGS::IsOpen())
		MTGS::WaitForClose();
	m_run_fullscreen_ui.store(false, std::memory_order_release);
}

// CPUThreadInitialize() has already initialized the configured input sources.
// The first-run defaults were generated on the UI thread, before these sources
// existed. Fill missing DualShock2 bindings in memory, not the native INI.
// Existing bindings (including explicit empty values and Jadyx remaps) win.
static void EnsureEmbeddedControllerBindings()
{
	bool changed = false;
	{
		auto lock = Host::GetSettingsLock();
		auto* si = Host::Internal::GetBaseSettingsLayer();
		if (!si)
			return;
		const bool xinput = si->GetStringValue("InputSources", "PreferredControllerSource", "SDL") == "XInput";
		const char* preferred = xinput ? "XInput" : "SDL";
		const char* alternate = xinput ? "SDL" : "XInput";
		for (u32 port = 0; port < 2; ++port)
		{
			const auto section = Pad::GetConfigSection(port);
			const auto* info = Pad::GetConfigControllerType(*si, section.c_str(), port);
			if (!info || info->type != Pad::ControllerType::DualShock2)
				continue;

			auto mapping = InputManager::GetGenericBindingMapping(fmt::format("{}-{}", preferred, port));
			if (mapping.empty())
				mapping = InputManager::GetGenericBindingMapping(fmt::format("{}-{}", alternate, port));
			if (mapping.empty())
			{
				Console.Warning("Jadyx: no initialized controller mapping for port %u", port + 1);
				continue;
			}
			unsigned filled = 0;
			for (const auto& binding : info->bindings)
			{
				if (binding.generic_mapping == GenericInputBinding::Unknown ||
					si->ContainsValue(section.c_str(), binding.name))
					continue;
				const auto it = std::find_if(mapping.begin(), mapping.end(),
					[&](const auto& item) { return item.first == binding.generic_mapping; });
				if (it != mapping.end() && !it->second.empty())
				{
					si->SetStringValue(section.c_str(), binding.name, it->second.c_str());
					++filled;
				}
			}
			if (filled)
			{
				changed = true;
				Console.WriteLn("Jadyx: filled %u missing controller bindings on port %u", filled, port + 1);
			}
		}
	}
	// Reload only after releasing the settings lock. No VM is running here.
	if (changed)
		VMManager::ReloadInputBindings(true);
}

void EmuThread::startVM(VMBootParameters boot_params)
{
	if (!isOnEmuThread())
	{
		const bool embedded = s_hub_embedded.load(std::memory_order_acquire);
		if (embedded)
			s_hub_boot_state.store(UWPHost::EmbeddedBootState::Starting, std::memory_order_release);
		if (!m_cpu_events.Queue([this, boot_params = std::move(boot_params)]() mutable { startVM(std::move(boot_params)); }) && embedded)
			s_hub_boot_state.store(UWPHost::EmbeddedBootState::Failed, std::memory_order_release);
		return;
	}
	if (m_shutdown_flag.load(std::memory_order_acquire) || VMManager::GetState() != VMState::Shutdown)
	{
		if (s_hub_embedded.load(std::memory_order_acquire))
			s_hub_boot_state.store(UWPHost::EmbeddedBootState::Failed, std::memory_order_release);
		return;
	}
	if (s_hub_embedded.load(std::memory_order_acquire))
		EnsureEmbeddedControllerBindings();
	// Determine whether to start fullscreen or not.
	const bool fullscreen = boot_params.fullscreen.value_or(Host::GetBaseBoolSettingValue("UI", "StartFullscreen", false));
	// VMManager opens the GS itself when necessary. Only the standalone
	// frontend needs its own fullscreen library before a normal disc boot.
	if (!s_hub_embedded.load(std::memory_order_acquire) && !startFullscreenUI(fullscreen))
		return;

	setFullscreen(fullscreen);

	auto hardcore_disable_callback = [this, fullscreen](std::string reason, VMBootRestartCallback restart_callback) {
		// Preserve the existing explicit consent prompt for resume/debug in
		// hardcore mode, even when the ordinary engine library is disabled.
		if (s_hub_embedded.load(std::memory_order_acquire) && !startFullscreenUI(fullscreen))
			return;
		MTGS::RunOnGSThread([reason = std::move(reason), restart_callback = std::move(restart_callback)]() {
			ImGuiFullscreen::OpenConfirmMessageDialog(Achievements::GetHardcoreModeDisableTitle(),
				Achievements::GetHardcoreModeDisableText(reason.c_str()),
				[restart_callback](bool confirmed) {
					if (confirmed)
						Host::RunOnCPUThread(restart_callback);
				});
		});
	};
	auto done_callback = [](VMBootResult result, const Error& error) {
		if (result != VMBootResult::StartupSuccess)
		{
			if (s_hub_embedded.load(std::memory_order_acquire))
			{
				Console.ErrorFmt("Embedded VM boot failed: {}", error.GetDescription());
				s_hub_boot_state.store(UWPHost::EmbeddedBootState::Failed, std::memory_order_release);
			}
			else
				Host::ReportErrorAsync(TRANSLATE_SV("QtHost", "Startup Error"), error.GetDescription());
			return;
		}
		if (Host::GetBoolSettingValue("UI", "StartPaused", false))
		{
			// When starting paused, redraw the window, so there's at least something there.
			MTGS::PresentCurrentFrame();
			Host::OnVMPaused();
		}
		else
		{
			// This will come back and call OnVMResumed().
			VMManager::SetState(VMState::Running);
		}
		InputManager::ReloadDevices();
		if (s_hub_embedded.load(std::memory_order_acquire))
			s_hub_boot_state.store(UWPHost::EmbeddedBootState::Active, std::memory_order_release);
	};
	if (s_hub_embedded.load(std::memory_order_acquire))
	{
		// Never open the engine's fullscreen consent UI over the Hub. A boot
		// requiring hardcore-mode consent fails until the Hub can ask itself.
		Error error;
		const auto result = VMManager::Initialize(boot_params, &error);
		done_callback(result, error);
	}
	else
		VMManager::InitializeAsync(boot_params, std::move(hardcore_disable_callback), std::move(done_callback));
}

void EmuThread::shutdownVM(bool save_state /* = true */)
{
	if (!isOnEmuThread())
	{
		runOnCPUThread([this, save_state]() { shutdownVM(save_state); });
		return;
	}
	if (!VMManager::HasValidVM())
		return;
	m_save_state_on_shutdown = save_state;
	VMManager::SetState(VMState::Stopping);
}

void EmuThread::destroyVM()
{
	m_was_paused_by_focus_loss = false;
	VMManager::Shutdown(m_save_state_on_shutdown);
	m_save_state_on_shutdown = false;
}

void EmuThread::runOnCPUThread(std::function<void()> function, bool block /* = false */)
{
	if (block && isOnEmuThread())
		function();
	else
		m_cpu_events.Queue(std::move(function), block);
}

void EmuThread::processEventQueue()
{
	while (m_cpu_events.ProcessNext())
	{
	}
}

void EmuThread::idleEventLoop()
{
	while (!m_shutdown_flag.load(std::memory_order_acquire))
	{
		processEventQueue();
		VMManager::IdlePollUpdate();

		const VMState state = VMManager::GetState();
		if (state != VMState::Shutdown && state != VMState::Paused)
			return;

		m_cpu_events.WaitForEvent(std::chrono::milliseconds(
			FullscreenUI::IsInitialized() ? FULLSCREEN_UI_CONTROLLER_POLLING_INTERVAL : BACKGROUND_CONTROLLER_POLLING_INTERVAL));
	}
}

void EmuThread::run()
{
	// UWP-specific initialization.
	const HRESULT hr = RoInitialize(RO_INIT_MULTITHREADED);
	if (FAILED(hr))
	{
		// Reuse Qt's translation for the startup error title.
		Host::ReportErrorAsync(TRANSLATE_SV("QtHost", "Startup Error"),
			fmt::format("Failed to initialize CPU thread WinRT apartment: {}", Error::CreateHResult(hr).GetDescription()));
		m_cpu_events.Close();
		return;
	}

	// Common host initialization (VM setup, etc).
	if (!VMManager::Internal::CPUThreadInitialize())
	{
		m_cpu_events.Close();
		VMManager::Internal::CPUThreadShutdown();
		RoUninitialize();
		return;
	}

	s_cpu_thread_initialized.store(true, std::memory_order_release);
	processEventQueue();
	if (!s_hub_embedded.load(std::memory_order_acquire) &&
		!m_shutdown_flag.load(std::memory_order_acquire) && VMManager::GetState() == VMState::Shutdown)
	{
		startFullscreenUI(Host::GetBaseBoolSettingValue("UI", "StartFullscreen", false));
	}

	// Main CPU thread loop.
	while (!m_shutdown_flag.load(std::memory_order_acquire))
	{
		switch (VMManager::GetState())
		{
			case VMState::Initializing:
				pxFailRel("Shouldn't be in the starting state");
				break;

			case VMState::Shutdown:
				if (!s_hub_embedded.load(std::memory_order_acquire) &&
					m_reopen_fullscreen_ui.load(std::memory_order_acquire))
					startFullscreenUI(isFullscreen());
				idleEventLoop();
				break;

			case VMState::Paused:
				idleEventLoop();
				break;

			case VMState::Running:
				processEventQueue();
				if (!m_shutdown_flag.load(std::memory_order_acquire) && VMManager::GetState() == VMState::Running)
					VMManager::Execute();
				break;

			case VMState::Resetting:
				VMManager::Reset();
				break;

			case VMState::Stopping:
				destroyVM();
				processEventQueue();
				if (s_hub_embedded.load(std::memory_order_acquire))
				{
					stopFullscreenUI();
					// destroyVM has finished its callbacks and settings reload; GS is closed.
					s_hub_boot_state.store(UWPHost::EmbeddedBootState::Stopped, std::memory_order_release);
				}
				else if (!m_shutdown_flag.load(std::memory_order_acquire) && !VMManager::HasValidVM() && !MTGS::IsOpen())
					startFullscreenUI(isFullscreen());
				break;

			default:
				break;
		}
	}

	// Teardown in reverse order.
	s_cpu_thread_initialized.store(false, std::memory_order_release);
	m_cpu_events.Close();
	UWPHost::CancelGameListRefresh();
	if (VMManager::HasValidVM() || VMManager::GetState() == VMState::Stopping)
		destroyVM();
	stopFullscreenUI();
	VMManager::Internal::CPUThreadShutdown();
	RoUninitialize();
}

void EmuThread::requestExit()
{
	s_exit_requested.store(true, std::memory_order_release);
	if (isOnEmuThread())
		stopInThread();
	else
		runOnCPUThread([this]() { stopInThread(); });
}

void EmuThread::onVMStopped()
{
	const bool standalone = !s_hub_embedded.load(std::memory_order_acquire);
	m_reopen_fullscreen_ui.store(standalone, std::memory_order_release);
	UWPHost::EnableGameListRefresh(standalone);
}

void EmuThread::onDisplayWindowResized(u32 width, u32 height, float scale)
{
	if (!isOnEmuThread())
	{
		runOnCPUThread([this, width, height, scale]() { onDisplayWindowResized(width, height, scale); });
		return;
	}
	if (MTGS::IsOpen())
		MTGS::ResizeDisplayWindow(width, height, scale);
}

bool EmuThread::isFullscreen() const
{
	return s_fullscreen.load(std::memory_order_acquire);
}

std::optional<WindowInfo> EmuThread::acquireRenderWindow(bool recreate_window)
{
	return UWPHost::GetRenderWindowInfo();
}

void EmuThread::releaseRenderWindow()
{
	// CoreWindow belongs to the app and stays alive until frontend shutdown.
}

void EmuThread::setFullscreen(bool fullscreen)
{
	UWPHost::SetFullscreen(fullscreen);
}

void EmuThread::onResizeRenderWindowRequested(s32 width, s32 height)
{
	UWPHost::ResizeDisplayWindow(width, height);
}

void EmuThread::onApplicationStateChanged(bool active)
{
	if (!isOnEmuThread())
	{
		runOnCPUThread([this, active]() { onApplicationStateChanged(active); });
		return;
	}
	// Clear the state of all keyboard binds.
	// That way, if we had a key held down, and lost focus, the bind won't be stuck enabled because we never
	// got the key release message, because it happened in another window which "stole" the event.
	if (!active)
		InputManager::ClearBindStateFromSource(InputManager::MakeHostKeyboardKey(0));
	if (!active && VMManager::GetState() == VMState::Running && m_pause_on_focus_loss)
	{
		m_was_paused_by_focus_loss = true;
		VMManager::SetPaused(true);
	}
	else if (active && std::exchange(m_was_paused_by_focus_loss, false) && VMManager::GetState() == VMState::Paused)
	{
		VMManager::SetPaused(false);
	}
}

void EmuThread::loadSettings(SettingsInterface& si, std::unique_lock<std::mutex>& lock)
{
	m_pause_on_focus_loss = si.GetBoolValue("UI", "PauseOnFocusLoss", false);
	s_mouse_lock.store(si.GetBoolValue("EmuCore", "EnableMouseLock", false), std::memory_order_release);
	s_hide_mouse_cursor.store(si.GetBoolValue("UI", "HideMouseCursor", false), std::memory_order_release);
}

void Host::LoadSettings(SettingsInterface& si, std::unique_lock<std::mutex>& lock)
{
	if (const auto thread = UWPHost::GetEmuThread())
		thread->loadSettings(si, lock);
}

void EmuThread::checkForSettingChanges(const Pcsx2Config& old_config)
{
	UWPHost::RunOnUIThread(&UWPHost::UpdateMouseMode);
}

void Host::CheckForSettingsChanges(const Pcsx2Config& old_config)
{
	if (const auto thread = UWPHost::GetEmuThread())
		thread->checkForSettingChanges(old_config);
}

std::optional<WindowInfo> Host::AcquireRenderWindow(bool recreate_window)
{
	const auto thread = UWPHost::GetEmuThread();
	return thread ? thread->acquireRenderWindow(recreate_window) : std::nullopt;
}

void Host::ReleaseRenderWindow()
{
	if (const auto thread = UWPHost::GetEmuThread())
		thread->releaseRenderWindow();
}

void Host::BeginPresentFrame()
{
}

void Host::RequestResizeHostDisplay(s32 width, s32 height)
{
	if (const auto thread = UWPHost::GetEmuThread())
		thread->onResizeRenderWindowRequested(width, height);
}

void Host::OnVMStarting()
{
	s_vm_generation.fetch_add(1, std::memory_order_acq_rel);
	UWPHost::RunOnUIThread(&UWPHost::UpdateMouseMode);
}

void Host::OnVMStarted()
{
	UWPHost::RunOnUIThread(&UWPHost::UpdateMouseMode);
}

void Host::OnVMDestroyed()
{
	s_shutdown_request.reset();
	s_vm_generation.fetch_add(1, std::memory_order_acq_rel);
	if (const auto thread = UWPHost::GetEmuThread())
		thread->onVMStopped();
	UWPHost::RunOnUIThread(&UWPHost::UpdateMouseMode);
}

void Host::OnVMPaused()
{
	UWPHost::RunOnUIThread(&UWPHost::UpdateMouseMode);
}

void Host::OnVMResumed()
{
	UWPHost::RunOnUIThread(&UWPHost::UpdateMouseMode);
}

void Host::OnGameChanged(const std::string& title, const std::string& elf_override, const std::string& disc_path,
	const std::string& disc_serial, u32 disc_crc, u32 current_crc)
{
}

void Host::OnPerformanceMetricsUpdated()
{
	// OSD handles this.
}

void Host::OnSaveStateLoading(const std::string_view filename)
{
	// OSD handles this.
}

void Host::OnSaveStateLoaded(const std::string_view filename, bool was_successful)
{
	// OSD handles this.
}

void Host::OnSaveStateSaved(const std::string_view filename)
{
	// OSD handles this.
}

void Host::OnAchievementsLoginRequested(Achievements::LoginRequestReason reason)
{
	// FullscreenUI handles login. The core reports token errors.
}

void Host::OnAchievementsLoginSuccess(char const* display_name, u32 points, u32 sc_points, u32 unread_msg)
{
	// rcheevos handles this.
}

void Host::OnAchievementsRefreshed()
{
	// FullscreenUI handles this.
}

void Host::OnAchievementsHardcoreModeChanged(bool enabled)
{
}

void Host::OnCoverDownloaderOpenRequested()
{
	// FullscreenUI handles this.
}

void Host::OnCreateMemoryCardOpenRequested()
{
	// FullscreenUI handles this.
}

bool Host::ShouldPreferHostFileSelector()
{
	return false;
}

void Host::OpenHostFileSelectorAsync(std::string_view title, bool select_directory, FileSelectorCallback callback,
	FileSelectorFilters filters, std::string_view initial_directory)
{
	callback(std::string());
}

void Host::PumpMessagesOnCPUThread()
{
	if (const auto thread = UWPHost::GetEmuThread())
		thread->processEventQueue();
}

void Host::RunOnCPUThread(std::function<void()> function, bool block /* = false */)
{
	if (const auto thread = UWPHost::GetEmuThread())
		thread->runOnCPUThread(std::move(function), block);
}

void Host::RunOnGSThread(std::function<void()> function)
{
	RunOnCPUThread([fn = std::move(function)]() { MTGS::RunOnGSThread(std::move(fn)); });
}

void Host::RefreshGameListAsync(bool invalidate_cache)
{
	UWPHost::RefreshGameList(invalidate_cache);
}

void Host::CancelGameListRefresh()
{
	UWPHost::CancelGameListRefresh();
}

void Host::RequestExitApplication(bool allow_confirm)
{
	UWPHost::RequestShutdown(allow_confirm, true, EmuConfig.SaveStateOnShutdown, true);
}

void Host::RequestExitBigPicture()
{
	RequestExitApplication(true);
}

void Host::RequestVMShutdown(bool allow_confirm, bool allow_save_state, bool default_save_state)
{
	UWPHost::RequestShutdown(allow_confirm, allow_save_state, default_save_state, false);
}

bool Host::IsFullscreen()
{
	const auto thread = UWPHost::GetEmuThread();
	return thread && thread->isFullscreen();
}

void Host::SetFullscreen(bool enabled)
{
	if (const auto thread = UWPHost::GetEmuThread())
		thread->setFullscreen(enabled);
}

void Host::OnCaptureStarted(const std::string& filename)
{
	// The core displays capture notifications.
}

void Host::OnCaptureStopped()
{
}

// The order the Arara frontend stores a controller in: PS2 button i, and the physical input numbered the same.
static constexpr const char* s_hub_pad_keys[] = {"Cross","Circle","Square","Triangle","L1","R1","L2","R2","L3","R3","Select","Start","Up","Down","Left","Right","LUp","LDown","LLeft","LRight","RUp","RDown","RLeft","RRight"};
static constexpr const char* s_hub_sdl_bindings[] = {"FaceSouth","FaceEast","FaceWest","FaceNorth","LeftShoulder","RightShoulder","+LeftTrigger","+RightTrigger","LeftStick","RightStick","Back","Start","DPadUp","DPadDown","DPadLeft","DPadRight","-LeftY","+LeftY","-LeftX","+LeftX","-RightY","+RightY","-RightX","+RightX"};
static constexpr const char* s_hub_xinput_bindings[] = {"A","B","X","Y","LeftShoulder","RightShoulder","+LeftTrigger","+RightTrigger","LeftStick","RightStick","Back","Start","DPadUp","DPadDown","DPadLeft","DPadRight","-LeftY","+LeftY","-LeftX","+LeftX","-RightY","+RightY","-RightX","+RightX"};
static_assert(std::size(s_hub_pad_keys) == 24 && std::size(s_hub_sdl_bindings) == 24 && std::size(s_hub_xinput_bindings) == 24);

// inputs[i]: the physical input of PS2 button i, 24 = none, -1 = leave as it is. The caller holds the settings lock.
void UWPHost::SetHubPadBindings(SettingsInterface& si, u32 pad, const std::array<int, 24>& inputs)
{
	const bool use_xinput = si.GetStringValue("InputSources", "PreferredControllerSource", "SDL") == "XInput";
	const std::string section = Pad::GetConfigSection(pad);
	const std::string prefix = fmt::format("{}-{}/", use_xinput ? "XInput" : "SDL", pad);
	for (size_t i = 0; i < inputs.size(); i++)
	{
		if (inputs[i] < 0 || inputs[i] > 24)
			continue;
		const std::string value = inputs[i] == 24 ? std::string() :
			prefix + (use_xinput ? s_hub_xinput_bindings[inputs[i]] : s_hub_sdl_bindings[inputs[i]]);
		si.SetStringValue(section.c_str(), s_hub_pad_keys[i], value.c_str());
	}
}

bool UWPHost::InitializeConfig()
{
	s_config_initialized = false;
	s_jadyx_settings_overlay = false;
	const auto ReportError = [](std::string_view message) {
		// Reuse Qt's translation for the startup error title.
		Host::ReportErrorAsync(TRANSLATE_SV("QtHost", "Startup Error"), message);
		return false;
	};
	Error error;

	EmuFolders::SetAppRoot();

	if (!EmuFolders::SetResourcesDirectory())
		return ReportError("Failed to initialize the resource directory. See the log for details.");

	if (!EmuFolders::SetDataDirectory(&error))
	{
		return ReportError(fmt::format("Failed to create data directory '{}': {}", EmuFolders::DataRoot, error.GetDescription()));
	}

	// Write crash dumps to the data directory, since that'll be accessible for certain.
	CrashHandler::SetWriteDirectory(EmuFolders::DataRoot);

	// Load main settings ini
	// A second embedded session finds the first one's layers, which are about to be destroyed.
	{
		auto lock = Host::GetSettingsLock();
		Host::Internal::SetBaseSettingsLayer(nullptr);
		Host::Internal::SetSecretsSettingsLayer(nullptr);
	}
	std::string path(Path::Combine(EmuFolders::Settings, "PCSX2.ini"));
	const bool settings_exists = FileSystem::FileExists(path.c_str());
	Console.WriteLn("Loading config from %s.", path.c_str());
	s_base_settings_interface = std::make_unique<INISettingsInterface>(std::move(path));
	Host::Internal::SetBaseSettingsLayer(s_base_settings_interface.get());

	if (!settings_exists || !s_base_settings_interface->Load() || !VMManager::Internal::CheckSettingsVersion())
	{
		// If the config file doesn't exist, probably good to assume this is a new install so don't prompt to overwrite.
		if (settings_exists && (s_hub_embedded.load(std::memory_order_acquire) || !ConfirmSettingsReset()))
			return false;

		VMManager::SetDefaultSettings(*s_base_settings_interface, true, true, true, true, true);
		s_base_settings_interface->SetIntValue("EmuCore/GS", "VsyncEnable", 1);

		auto lock = Host::GetSettingsLock();
		// Make sure we can actually save the config, and the user doesn't have some permission issue.
		if (!s_base_settings_interface->Save(&error))
		{
			return ReportError(fmt::format("Failed to save settings '{}': {}", s_base_settings_interface->GetFileName(), error.GetDescription()));
		}
	}

	// Layer secrets ini on top
	const std::string secrets_path(Path::Combine(EmuFolders::Settings, "secrets.ini"));
	const bool secrets_settings_exists = FileSystem::FileExists(secrets_path.c_str());
	Console.WriteLn("Loading secrets from %s.", secrets_path.c_str());
	s_secrets_settings_interface = std::make_unique<INISettingsInterface>(secrets_path);
	Host::Internal::SetSecretsSettingsLayer(s_secrets_settings_interface.get());
	if (!secrets_settings_exists || !s_secrets_settings_interface->Load())
	{
		if (!s_secrets_settings_interface->Save(&error))
		{
			return ReportError(fmt::format("Failed to save secrets '{}': {}", s_secrets_settings_interface->GetFileName(), error.GetDescription()));
		}
	}

	if (!UWPHost::InstallTranslator())
		return ReportError("Failed to initialize translations and fonts. See the log for details.");

	// Jadyx owns the frontend; apply its opt-in PS2 graphics settings only
	// in embedded mode, after the native defaults and before startup loads them.
	// No existing INI, BIOS, card or state is replaced by the frontend.
	if (s_hub_embedded.load(std::memory_order_acquire))
	{
		// Runtime-only marker for the GS compositor; never written to PCSX2.ini.
		s_jadyx_settings_overlay = true;
		s_base_settings_interface->SetBoolValue("Jadyx", "Embedded", true);
		// Arara draws the only menu (Menu + View). L3 + R3 belong to the game.
		s_base_settings_interface->DeleteValue("Hotkeys", "OpenPauseMenu");
		// Arara owns local achievements. Never enable native RA account modes in the embedded session.
		s_base_settings_interface->SetBoolValue("Achievements","Enabled",false);
		s_base_settings_interface->SetBoolValue("Achievements","ChallengeMode",false);
		s_base_settings_interface->SetBoolValue("Achievements","UseRAIntegration",false);
		const auto session_path = Path::Combine(EmuFolders::DataRoot, "jadyx-ps2-session.ini");
		const bool session_exists = FileSystem::FileExists(session_path.c_str());
		INISettingsInterface jadyx_settings(session_exists ? session_path : Path::Combine(EmuFolders::DataRoot, "jadyx-ps2.ini"));
		if (jadyx_settings.Load())
		{
			s_jadyx_settings_overlay = true;
			int resolution = 0, vsync = -1;
			if (jadyx_settings.GetIntValue("Graphics", "Resolution", &resolution) &&
				resolution >= 1 && resolution <= 8)
			{
				s_base_settings_interface->SetFloatValue("EmuCore/GS", "upscale_multiplier", static_cast<float>(resolution));
				s_base_settings_interface->SetBoolValue("Jadyx", "ExplicitUpscale", true);
			}
			if (jadyx_settings.GetIntValue("Graphics", "Vsync", &vsync) && (vsync == 0 || vsync == 1))
				s_base_settings_interface->SetBoolValue("EmuCore/GS", "VsyncEnable", vsync != 0);
			// Only keys exposed by the Jadyx UI are accepted. Do not load arbitrary
			// paths or arbitrary INI sections into the native configuration.
			const auto apply_bool = [&](const char* page, const char* key, const char* section, const char* native_key) {
				int value = -1;
				if (jadyx_settings.GetIntValue(page, key, &value) && (value == 0 || value == 1))
					s_base_settings_interface->SetBoolValue(section, native_key, value != 0);
			};
			const auto apply_int = [&](const char* page, const char* key, const char* section, const char* native_key,
				int min, int max) {
				int value = -1;
				if (jadyx_settings.GetIntValue(page, key, &value) && value >= min && value <= max)
					s_base_settings_interface->SetIntValue(section, native_key, value);
			};
			// Validated Arara profile keys. Keep -1/inherit and malformed values out of native settings.
			const auto apply_offset = [&](const char* page, const char* key, const char* section, const char* native_key, int min, int max, int offset) {
				int value;
				if (jadyx_settings.GetIntValue(page,key,&value) && value>=min && value<=max)
					s_base_settings_interface->SetIntValue(section,native_key,value+offset);
			};
			const auto apply_float = [&](const char* page, const char* key, const char* section, const char* native_key, int min, int max, float factor) {
				int value;
				if (jadyx_settings.GetIntValue(page,key,&value) && value>=min && value<=max)
					s_base_settings_interface->SetFloatValue(section,native_key,value*factor);
			};
			const auto apply_choice = [&](const char* page,const char* key,const char* section,const char* native_key,std::initializer_list<const char*> choices) {
				int value;
				if(jadyx_settings.GetIntValue(page,key,&value) && value>=0 && static_cast<size_t>(value)<choices.size())
					s_base_settings_interface->SetStringValue(section,native_key,choices.begin()[value]);
			};
			const auto apply_index = [&](const char* page,const char* key,const char* section,const char* native_key,std::initializer_list<int> choices) {
				int value;
				if(jadyx_settings.GetIntValue(page,key,&value) && value>=0 && static_cast<size_t>(value)<choices.size())
					s_base_settings_interface->SetIntValue(section,native_key,choices.begin()[value]);
			};
			const auto apply_speed = [&](const char* page,const char* key,const char* native_key) {
				constexpr float speeds[]={0.05f,0.10f,0.25f,0.50f,0.75f,0.90f,1.0f,1.10f,1.20f,1.50f,1.75f,2.0f,3.0f,4.0f,5.0f,10.0f};
				int value;
				if(jadyx_settings.GetIntValue(page,key,&value) && value>=0 && static_cast<size_t>(value)<std::size(speeds))
					s_base_settings_interface->SetFloatValue("Framerate",native_key,speeds[value]);
			};
			apply_bool("Graphics", "SyncToHostRefreshRate", "EmuCore/GS", "SyncToHostRefreshRate");
			apply_bool("Graphics", "UseVSyncForTiming", "EmuCore/GS", "UseVSyncForTiming");
			apply_bool("Graphics", "SoftwareMipmaps", "EmuCore/GS", "mipmap");
			apply_bool("Graphics", "UseDebugDevice", "EmuCore/GS", "UseDebugDevice");
			apply_bool("Graphics", "UseDebugBlend", "EmuCore/GS", "UseDebugBlend");
			apply_choice("Graphics", "FMVAspectRatioSwitch", "EmuCore/GS", "FMVAspectRatioSwitch", {"Off","Auto 4:3/3:2","4:3","16:9","10:7"});
			apply_int("Graphics", "TextureFilter", "EmuCore/GS", "filter", 0, 3);
			apply_int("Graphics", "PresentFilter", "EmuCore/GS", "linear_present_mode", 0, 2);
			apply_int("Graphics", "Deinterlace", "EmuCore/GS", "deinterlace_mode", 0, 9);
			apply_int("Graphics", "Dither", "EmuCore/GS", "dithering_ps2", 0, 3);
			apply_int("Graphics", "BlendAccuracy", "EmuCore/GS", "accurate_blending_unit", 0, 5);
			apply_int("Graphics", "TexturePreload", "EmuCore/GS", "texture_preloading", 0, 2);
			apply_int("Graphics", "CAS", "EmuCore/GS", "CASMode", 0, 2);
			apply_int("Graphics", "CASSharpness", "EmuCore/GS", "CASSharpness", 0, 100);
			apply_index("Graphics", "Anisotropy", "EmuCore/GS", "MaxAnisotropy", {0,2,4,8,16});
			apply_bool("Graphics", "IntegerScale", "EmuCore/GS", "IntegerScaling");
			apply_bool("Graphics", "DisableInterlaceOffset", "EmuCore/GS", "disable_interlace_offset");
			apply_bool("Graphics", "ScreenOffsets", "EmuCore/GS", "pcrtc_offsets");
			apply_bool("Graphics", "Overscan", "EmuCore/GS", "pcrtc_overscan");
			apply_bool("Graphics", "FXAA", "EmuCore/GS", "fxaa");
			apply_bool("Graphics", "HardwareMipmaps", "EmuCore/GS", "hw_mipmap");
			apply_bool("Graphics", "AA1", "EmuCore/GS", "HWAA1");
			apply_bool("Graphics", "AccurateAlpha", "EmuCore/GS", "HWAccurateAlphaTest");
			apply_bool("Graphics", "SkipDuplicate", "EmuCore/GS", "SkipDuplicateFrames");
			apply_bool("Graphics", "ShowFPS", "EmuCore/GS", "OsdShowFPS");
			apply_bool("Graphics", "ShowSpeed", "EmuCore/GS", "OsdShowSpeed");
			apply_bool("Graphics", "ShowVPS", "EmuCore/GS", "OsdShowVPS");
			apply_bool("Graphics", "ShowResolution", "EmuCore/GS", "OsdShowResolution");
			apply_bool("Graphics", "ShowCPU", "EmuCore/GS", "OsdShowCPU");
			apply_bool("Graphics", "ShowGPU", "EmuCore/GS", "OsdShowGPU");
			apply_bool("Graphics", "ShowIndicators", "EmuCore/GS", "OsdShowIndicators");
			apply_bool("Graphics", "OsdBoldText", "EmuCore/GS", "OsdBoldText");
			apply_bool("Graphics", "OsdShowVersion", "EmuCore/GS", "OsdShowVersion");
			apply_bool("Graphics", "OsdShowHardwareInfo", "EmuCore/GS", "OsdShowHardwareInfo");
			apply_bool("Graphics", "OsdShowGSStats", "EmuCore/GS", "OsdShowGSStats");
			apply_bool("Graphics", "OsdShowGPUDebug", "EmuCore/GS", "OsdShowGPUDebug");
			apply_bool("Graphics", "OsdShowGPUStats", "EmuCore/GS", "OsdShowGPUStats");
			apply_bool("Graphics", "OsdShowFrameTimes", "EmuCore/GS", "OsdShowFrameTimes");
			apply_bool("Graphics", "OsdShowSettings", "EmuCore/GS", "OsdShowSettings");
			apply_bool("Graphics", "OsdshowPatches", "EmuCore/GS", "OsdshowPatches");
			apply_bool("Graphics", "OsdShowInputs", "EmuCore/GS", "OsdShowInputs");
			apply_bool("Graphics", "OsdShowVideoCapture", "EmuCore/GS", "OsdShowVideoCapture");
			apply_bool("Graphics", "OsdShowInputRec", "EmuCore/GS", "OsdShowInputRec");
			apply_bool("Graphics", "OsdShowTextureReplacements", "EmuCore/GS", "OsdShowTextureReplacements");
			apply_bool("Graphics", "OrganizeScreenshotsByGame", "EmuCore/GS", "OrganizeScreenshotsByGame");
			apply_bool("Graphics", "OrganizeVideoCaptureByGame", "EmuCore/GS", "OrganizeVideoCaptureByGame");
			apply_bool("Graphics", "autoflush_sw", "EmuCore/GS", "autoflush_sw");
			apply_bool("Graphics", "DisablePrimitiveID", "EmuCore/GS", "DisablePrimitiveID");
			apply_int("Graphics", "VsyncQueueSize", "EmuCore/GS", "VsyncQueueSize", 0, 3);
			apply_int("Graphics", "extrathreads", "EmuCore/GS", "extrathreads", 0, 10);
			apply_int("Graphics", "OsdMessagesPos", "EmuCore/GS", "OsdMessagesPos", 0, 9);
			apply_int("Graphics", "OsdPerformancePos", "EmuCore/GS", "OsdPerformancePos", 0, 9);
			apply_float("Graphics", "OsdScale", "EmuCore/GS", "OsdScale", 25, 500, 1.0f);
			apply_float("Graphics", "OsdMargin", "EmuCore/GS", "OsdMargin", 0, 100, 1.0f);
			apply_bool("Graphics", "pcrtc_antiblur", "EmuCore/GS", "pcrtc_antiblur");
			apply_bool("Graphics", "HWROV", "EmuCore/GS", "HWROV");
			apply_bool("Graphics", "UserHacks", "EmuCore/GS", "UserHacks");
			apply_bool("Graphics", "UserHacks_CPU_FB_Conversion", "EmuCore/GS", "UserHacks_CPU_FB_Conversion");
			apply_bool("Graphics", "UserHacks_DisableDepthSupport", "EmuCore/GS", "UserHacks_DisableDepthSupport");
			apply_bool("Graphics", "UserHacks_Disable_Safe_Features", "EmuCore/GS", "UserHacks_Disable_Safe_Features");
			apply_bool("Graphics", "UserHacks_DisableRenderFixes", "EmuCore/GS", "UserHacks_DisableRenderFixes");
			apply_bool("Graphics", "preload_frame_with_gs_data", "EmuCore/GS", "preload_frame_with_gs_data");
			apply_bool("Graphics", "UserHacks_DisablePartialInvalidation", "EmuCore/GS", "UserHacks_DisablePartialInvalidation");
			apply_bool("Graphics", "UserHacks_ReadTCOnClose", "EmuCore/GS", "UserHacks_ReadTCOnClose");
			apply_bool("Graphics", "UserHacks_EstimateTextureRegion", "EmuCore/GS", "UserHacks_EstimateTextureRegion");
			apply_bool("Graphics", "paltex", "EmuCore/GS", "paltex");
			apply_bool("Graphics", "UserHacks_DrawBuffering", "EmuCore/GS", "UserHacks_DrawBuffering");
			apply_bool("Graphics", "UserHacks_align_sprite_X", "EmuCore/GS", "UserHacks_align_sprite_X");
			apply_bool("Graphics", "UserHacks_merge_pp_sprite", "EmuCore/GS", "UserHacks_merge_pp_sprite");
			apply_bool("Graphics", "UserHacks_ForceEvenSpritePosition", "EmuCore/GS", "UserHacks_ForceEvenSpritePosition");
			apply_bool("Graphics", "UserHacks_NativePaletteDraw", "EmuCore/GS", "UserHacks_NativePaletteDraw");
			apply_bool("Graphics", "LoadTextureReplacements", "EmuCore/GS", "LoadTextureReplacements");
			apply_bool("Graphics", "LoadTextureReplacementsAsync", "EmuCore/GS", "LoadTextureReplacementsAsync");
			apply_bool("Graphics", "PrecacheTextureReplacements", "EmuCore/GS", "PrecacheTextureReplacements");
			apply_bool("Graphics", "DumpReplaceableTextures", "EmuCore/GS", "DumpReplaceableTextures");
			apply_bool("Graphics", "DumpReplaceableMipmaps", "EmuCore/GS", "DumpReplaceableMipmaps");
			apply_bool("Graphics", "DumpTexturesWithFMVActive", "EmuCore/GS", "DumpTexturesWithFMVActive");
			apply_bool("Graphics", "ShadeBoost", "EmuCore/GS", "ShadeBoost");
			apply_bool("Graphics", "DisableFramebufferFetch", "EmuCore/GS", "DisableFramebufferFetch");
			apply_bool("Graphics", "DisableShaderCache", "EmuCore/GS", "DisableShaderCache");
			apply_bool("Graphics", "DisableVertexShaderExpand", "EmuCore/GS", "DisableVertexShaderExpand");
			apply_int("Graphics", "ScreenshotSize", "EmuCore/GS", "ScreenshotSize", 0, 2);
			apply_int("Graphics", "ScreenshotFormat", "EmuCore/GS", "ScreenshotFormat", 0, 2);
			apply_int("Graphics", "ScreenshotQuality", "EmuCore/GS", "ScreenshotQuality", 1, 100);
			apply_float("Graphics", "StretchY", "EmuCore/GS", "StretchY", 10, 300, 1.0f);
			apply_int("Graphics", "CropLeft", "EmuCore/GS", "CropLeft", 0, 720);
			apply_int("Graphics", "CropTop", "EmuCore/GS", "CropTop", 0, 720);
			apply_int("Graphics", "CropRight", "EmuCore/GS", "CropRight", 0, 720);
			apply_int("Graphics", "CropBottom", "EmuCore/GS", "CropBottom", 0, 720);
			apply_int("Graphics", "UserHacks_CPUSpriteRenderBW", "EmuCore/GS", "UserHacks_CPUSpriteRenderBW", 0, 10);
			apply_int("Graphics", "UserHacks_CPUSpriteRenderLevel", "EmuCore/GS", "UserHacks_CPUSpriteRenderLevel", 0, 2);
			apply_int("Graphics", "UserHacks_CPUCLUTRender", "EmuCore/GS", "UserHacks_CPUCLUTRender", 0, 2);
			apply_int("Graphics", "UserHacks_GPUTargetCLUTMode", "EmuCore/GS", "UserHacks_GPUTargetCLUTMode", 0, 2);
			apply_int("Graphics", "UserHacks_AutoFlushLevel", "EmuCore/GS", "UserHacks_AutoFlushLevel", 0, 2);
			apply_int("Graphics", "UserHacks_TextureInsideRt", "EmuCore/GS", "UserHacks_TextureInsideRt", 0, 2);
			apply_int("Graphics", "UserHacks_Limit24BitDepth", "EmuCore/GS", "UserHacks_Limit24BitDepth", 0, 2);
			apply_int("Graphics", "UserHacks_round_sprite_offset", "EmuCore/GS", "UserHacks_round_sprite_offset", 0, 2);
			apply_int("Graphics", "UserHacks_BilinearHack", "EmuCore/GS", "UserHacks_BilinearHack", 0, 2);
			apply_int("Graphics", "UserHacks_SkipDraw_Start", "EmuCore/GS", "UserHacks_SkipDraw_Start", 0, 5000);
			apply_int("Graphics", "UserHacks_SkipDraw_End", "EmuCore/GS", "UserHacks_SkipDraw_End", 0, 5000);
			apply_int("Graphics", "UserHacks_HalfPixelOffset", "EmuCore/GS", "UserHacks_HalfPixelOffset", 0, 5);
			apply_int("Graphics", "UserHacks_native_scaling", "EmuCore/GS", "UserHacks_native_scaling", 0, 4);
			apply_int("Graphics", "ShadeBoost_Brightness", "EmuCore/GS", "ShadeBoost_Brightness", 1, 100);
			apply_int("Graphics", "ShadeBoost_Contrast", "EmuCore/GS", "ShadeBoost_Contrast", 1, 100);
			apply_int("Graphics", "ShadeBoost_Gamma", "EmuCore/GS", "ShadeBoost_Gamma", 1, 100);
			apply_int("Graphics", "ShadeBoost_Saturation", "EmuCore/GS", "ShadeBoost_Saturation", 1, 100);
			apply_int("Graphics", "TVShader", "EmuCore/GS", "TVShader", 0, 7);
			apply_int("Graphics", "HWDownloadMode", "EmuCore/GS", "HWDownloadMode", 0, 4);
			apply_int("Graphics", "GSDumpCompression", "EmuCore/GS", "GSDumpCompression", 0, 2);
			apply_offset("Graphics", "TriFilterIndex", "EmuCore/GS", "TriFilter", 0, 3, -1);
			apply_offset("Graphics", "UserHacks_TCOffsetX", "EmuCore/GS", "UserHacks_TCOffsetX", 0, 8192, -4096);
			apply_offset("Graphics", "UserHacks_TCOffsetY", "EmuCore/GS", "UserHacks_TCOffsetY", 0, 8192, -4096);
			apply_int("Audio", "OutputLatency", "SPU2/Output", "OutputLatencyMS", 1, 500);
			apply_choice("Audio", "Sync", "SPU2/Output", "SyncMode", {"Disabled","TimeStretch"});
			apply_choice("Audio", "Expansion", "SPU2/Output", "ExpansionMode", {"Disabled","StereoLFE","Quadraphonic","QuadraphonicLFE","Surround51","Surround71"});
			apply_choice("Audio", "Backend", "SPU2/Output", "Backend", {"Null","Cubeb","SDL"});
			apply_int("Audio", "StretchSequenceLengthMS", "SPU2/Output", "StretchSequenceLengthMS", 20, 100);
			apply_int("Audio", "StretchSeekWindowMS", "SPU2/Output", "StretchSeekWindowMS", 10, 30);
			apply_int("Audio", "StretchOverlapMS", "SPU2/Output", "StretchOverlapMS", 5, 15);
			apply_bool("Audio", "StretchUseQuickSeek", "SPU2/Output", "StretchUseQuickSeek");
			apply_bool("Audio", "StretchUseAAFilter", "SPU2/Output", "StretchUseAAFilter");
			apply_bool("System", "EnableThreadPinning", "EmuCore", "EnableThreadPinning");
			apply_bool("System", "CdvdPrecache", "EmuCore", "CdvdPrecache");
			apply_bool("System", "CdvdVerboseReads", "EmuCore", "CdvdVerboseReads");
			apply_bool("System", "InhibitScreensaver", "EmuCore", "InhibitScreensaver");
			apply_bool("System", "WarnAboutUnsafeSettings", "EmuCore", "WarnAboutUnsafeSettings");
			apply_bool("System", "ManuallySetRealTimeClock", "EmuCore", "ManuallySetRealTimeClock");
			apply_int("System", "RtcYear", "EmuCore", "RtcYear", 0, 99);
			apply_int("System", "RtcMonth", "EmuCore", "RtcMonth", 1, 12);
			apply_int("System", "RtcDay", "EmuCore", "RtcDay", 1, 31);
			apply_int("System", "RtcHour", "EmuCore", "RtcHour", 0, 23);
			apply_int("System", "RtcMinute", "EmuCore", "RtcMinute", 0, 59);
			apply_int("System", "RtcSecond", "EmuCore", "RtcSecond", 0, 59);
			apply_bool("System", "EnableEE", "EmuCore/CPU/Recompiler", "EnableEE");
			apply_bool("System", "EnableIOP", "EmuCore/CPU/Recompiler", "EnableIOP");
			apply_bool("System", "EnableVU0", "EmuCore/CPU/Recompiler", "EnableVU0");
			apply_bool("System", "EnableVU1", "EmuCore/CPU/Recompiler", "EnableVU1");
			apply_bool("System", "EnableFastmem", "EmuCore/CPU/Recompiler", "EnableFastmem");
			apply_bool("System", "PauseOnTLBMiss", "EmuCore/CPU/Recompiler", "PauseOnTLBMiss");
			apply_bool("System", "ExtraMemory", "EmuCore/CPU", "ExtraMemory");
			apply_offset("System", "EECycleRate", "EmuCore/Speedhacks", "EECycleRate", 0, 6, -3);
			apply_int("System", "EECycleSkip", "EmuCore/Speedhacks", "EECycleSkip", 0, 3);
			apply_bool("System", "MTVU", "EmuCore/Speedhacks", "vuThread");
			apply_bool("System", "FastCDVD", "EmuCore/Speedhacks", "fastCDVD");
			apply_speed("System", "NormalSpeed", "NominalScalar");
			apply_speed("System", "FastSpeed", "TurboScalar");
			apply_speed("System", "SlowSpeed", "SlomoScalar");
			apply_bool("System", "FpuMulHack", "EmuCore/Gamefixes", "FpuMulHack");
			apply_bool("System", "SoftwareRendererFMVHack", "EmuCore/Gamefixes", "SoftwareRendererFMVHack");
			apply_bool("System", "SkipMPEGHack", "EmuCore/Gamefixes", "SkipMPEGHack");
			apply_bool("System", "GoemonTlbHack", "EmuCore/Gamefixes", "GoemonTlbHack");
			apply_bool("System", "EETimingHack", "EmuCore/Gamefixes", "EETimingHack");
			apply_bool("System", "InstantDMAHack", "EmuCore/Gamefixes", "InstantDMAHack");
			apply_bool("System", "OPHFlagHack", "EmuCore/Gamefixes", "OPHFlagHack");
			apply_bool("System", "GIFFIFOHack", "EmuCore/Gamefixes", "GIFFIFOHack");
			apply_bool("System", "DMABusyHack", "EmuCore/Gamefixes", "DMABusyHack");
			apply_bool("System", "VIF1StallHack", "EmuCore/Gamefixes", "VIF1StallHack");
			apply_bool("System", "VIFFIFOHack", "EmuCore/Gamefixes", "VIFFIFOHack");
			apply_bool("System", "FullVU0SyncHack", "EmuCore/Gamefixes", "FullVU0SyncHack");
			apply_bool("System", "IbitHack", "EmuCore/Gamefixes", "IbitHack");
			apply_bool("System", "VuAddSubHack", "EmuCore/Gamefixes", "VuAddSubHack");
			apply_bool("System", "VUSyncHack", "EmuCore/Gamefixes", "VUSyncHack");
			apply_bool("System", "XgKickHack", "EmuCore/Gamefixes", "XgKickHack");
			apply_bool("System", "BlitInternalFPSHack", "EmuCore/Gamefixes", "BlitInternalFPSHack");
			apply_bool("System", "INTC", "EmuCore/Speedhacks", "IntcStat");
			apply_bool("System", "WaitLoop", "EmuCore/Speedhacks", "WaitLoop");
			apply_bool("System", "VUFlag", "EmuCore/Speedhacks", "vuFlagHack");
			apply_bool("System", "InstantVU1", "EmuCore/Speedhacks", "vu1Instant");
			apply_bool("System", "EECache", "EmuCore/CPU/Recompiler", "EnableEECache");
			apply_int("System", "EERounding", "EmuCore/CPU", "FPU.Roundmode", 0, 3);
			apply_int("System", "EEDivRounding", "EmuCore/CPU", "FPUDiv.Roundmode", 0, 3);
			apply_int("System", "VU0Rounding", "EmuCore/CPU", "VU0.Roundmode", 0, 3);
			apply_int("System", "VU1Rounding", "EmuCore/CPU", "VU1.Roundmode", 0, 3);
			apply_bool("Saves", "Slot3", "MemoryCards", "Multitap1_Slot2_Enable");
			apply_bool("Saves", "Slot4", "MemoryCards", "Multitap1_Slot3_Enable");
			apply_bool("Saves", "Slot5", "MemoryCards", "Multitap1_Slot4_Enable");
			apply_bool("Saves", "Slot6", "MemoryCards", "Multitap2_Slot2_Enable");
			apply_bool("Saves", "Slot7", "MemoryCards", "Multitap2_Slot3_Enable");
			apply_bool("Saves", "Slot8", "MemoryCards", "Multitap2_Slot4_Enable");
			apply_bool("Saves", "BackupSavestate", "EmuCore", "BackupSavestate");
			apply_int("Saves", "CompressionType", "EmuCore", "SavestateCompressionType", 0, 2);
			apply_int("Saves", "CompressionLevel", "EmuCore", "SavestateCompressionRatio", 0, 3);
			// Keep legacy profile indices stable; clamp the two formerly exposed invalid values.
			apply_index("Audio", "ExpandBlockSize", "SPU2/Output", "ExpandBlockSize", {256,256,512,1024,2048,4096,4096});
			apply_float("Audio", "ExpandCircularWrap", "SPU2/Output", "ExpandCircularWrap", 0, 360, 1.0f);
			const auto apply_signed_percent = [&](const char* key) {
				int value;
				if(jadyx_settings.GetIntValue("Audio",key,&value) && value>=0 && value<=200)
					s_base_settings_interface->SetFloatValue("SPU2/Output",key,(value-100)/100.0f);
			};
			apply_signed_percent("ExpandShift");
			apply_signed_percent("ExpandFocus");
			apply_float("Audio", "ExpandDepth", "SPU2/Output", "ExpandDepth", 0, 500, 0.01f);
			apply_float("Audio", "ExpandCenterImage", "SPU2/Output", "ExpandCenterImage", 0, 100, 0.01f);
			apply_float("Audio", "ExpandFrontSeparation", "SPU2/Output", "ExpandFrontSeparation", 0, 1000, 0.01f);
			apply_float("Audio", "ExpandRearSeparation", "SPU2/Output", "ExpandRearSeparation", 0, 1000, 0.01f);
			apply_int("Audio", "ExpandLowCutoff", "SPU2/Output", "ExpandLowCutoff", 0, 100);
			apply_int("Audio", "ExpandHighCutoff", "SPU2/Output", "ExpandHighCutoff", 0, 100);
			int aspect = -1;
			static constexpr const char* aspects[] = {"Auto 4:3/3:2", "4:3", "16:9", "Stretch", "10:7"};
			if (jadyx_settings.GetIntValue("Graphics", "Aspect", &aspect) && aspect >= 0 && aspect <= 5)
				s_base_settings_interface->SetStringValue("EmuCore/GS", "AspectRatio", aspects[aspect==5?0:aspect]);
			// Auto display keeps the native compositor's patch-aware aspect calculation.
			// Enable widescreen patches only for a genuinely wide output surface.
			const bool wide_display = s_hub_panel_height != 0 &&
				static_cast<double>(s_hub_panel_width)/s_hub_panel_height >= 1.70;
			s_base_settings_interface->SetBoolValue("Jadyx","WideDisplay",wide_display);
			s_base_settings_interface->SetBoolValue("Jadyx","AutoDisplayAspect",aspect==5);
			apply_bool("Graphics", "Widescreen", "EmuCore", "EnableWideScreenPatches");
			if(aspect==5)
				s_base_settings_interface->SetBoolValue("EmuCore","EnableWideScreenPatches",wide_display);
			apply_bool("Graphics", "NoInterlace", "EmuCore", "EnableNoInterlacingPatches");
			apply_int("Audio", "Volume", "SPU2/Output", "StandardVolume", 0, 200);
			apply_int("Audio", "FastVolume", "SPU2/Output", "FastForwardVolume", 0, 200);
			apply_bool("Audio", "Mute", "SPU2/Output", "OutputMuted");
			apply_int("Audio", "Buffer", "SPU2/Output", "BufferMS", 10, 500);
			apply_bool("Audio", "MinimalLatency", "SPU2/Output", "OutputLatencyMinimal");
			apply_bool("System", "HostFs", "EmuCore", "HostFs");
			apply_bool("System", "FastBoot", "EmuCore", "EnableFastBoot");
			apply_bool("System", "FastForwardBoot", "EmuCore", "EnableFastBootFastForward");
			apply_bool("System", "GameFixes", "EmuCore", "EnableGameFixes");
			apply_bool("System", "Cheats", "EmuCore", "EnableCheats");
			apply_bool("System", "Patches", "EmuCore", "EnablePatches");
			apply_bool("Controls", "EnhancedSDL", "InputSources", "SDLControllerEnhancedMode");
			apply_bool("Controls", "SDLPlayerLED", "InputSources", "SDLPS5PlayerLED");
			apply_bool("Saves", "Slot1", "MemoryCards", "Slot1_Enable");
			apply_bool("Saves", "Slot2", "MemoryCards", "Slot2_Enable");
			apply_bool("Saves", "SaveOnShutdown", "EmuCore", "SaveStateOnShutdown");
			apply_bool("Controls", "Multitap1", "Pad", "MultitapPort1");
			apply_bool("Controls", "Multitap2", "Pad", "MultitapPort2");
			const auto& pad_keys = s_hub_pad_keys;
			const auto& sdl_bindings = s_hub_sdl_bindings;
			const auto& xinput_bindings = s_hub_xinput_bindings;
			const bool use_xinput = s_base_settings_interface->GetStringValue("InputSources", "PreferredControllerSource", "SDL") == "XInput";
			const bool source_enabled = s_base_settings_interface->GetBoolValue("InputSources", use_xinput ? "XInput" : "SDL", !use_xinput);
			for (unsigned pad=0; pad<8; ++pad) {
				const auto section=Pad::GetConfigSection(pad);
				const auto profile_prefix=pad==0?std::string():fmt::format("P{}_",pad+1);
				const auto profile_key=[&](const char* key){return profile_prefix+key;};
				const auto type_key=profile_key("ControllerType");
				int type;
				if(jadyx_settings.GetIntValue("Controls",type_key.c_str(),&type) && (type==0||type==1))
					s_base_settings_interface->SetStringValue(section.c_str(),"Type",type?"DualShock2":"None");
				for(const auto& [key,native_key,maximum]: std::array<std::tuple<const char*,const char*,int>,3>{{
					{"Deadzone","Deadzone",50},{"VibrationLarge","LargeMotorScale",100},{"VibrationSmall","SmallMotorScale",100}}}) {
					const auto profile=profile_key(key);
					apply_float("Controls",profile.c_str(),section.c_str(),native_key,0,maximum,0.01f);
				}
				if(!source_enabled || s_base_settings_interface->GetStringValue(section.c_str(),"Type",pad==0?"DualShock2":"None")!="DualShock2")continue;
				const auto prefix=fmt::format("{}-{}/",use_xinput?"XInput":"SDL",pad);
				std::array<int, 24> inputs;
				for(size_t i=0;i<inputs.size();++i) {
					const auto key=profile_prefix+"Bind_"+pad_keys[i];
					if(jadyx_settings.GetIntValue("Controls",key.c_str(),&inputs[i]) && inputs[i]>=0 && inputs[i]<=24)continue;
					// The native defaults map a port only if a controller type was already chosen for it, so port 2
					// came without a single button. What nobody chose is the same button of the same controller.
					inputs[i]=s_base_settings_interface->GetStringValue(section.c_str(),pad_keys[i],"").empty()?static_cast<int>(i):-1;
				}
				UWPHost::SetHubPadBindings(*s_base_settings_interface,pad,inputs);
				for(const char* motor:{"LargeMotor","SmallMotor"})
					if(s_base_settings_interface->GetStringValue(section.c_str(),motor,"").empty())
						s_base_settings_interface->SetStringValue(section.c_str(),motor,(prefix+motor).c_str());
				// The frontend indices encode native PS2 target names and physical triggers.
				for(unsigned macro=1;macro<=16;++macro){
					const auto native=fmt::format("Macro{}",macro);
					const auto profile=profile_prefix+native;
					int trigger;
					if(jadyx_settings.GetIntValue("Controls",(profile+"Trigger").c_str(),&trigger) && trigger>=0 && trigger<=24){
						if(trigger==24)s_base_settings_interface->SetStringList(section.c_str(),native.c_str(),{});
						else s_base_settings_interface->SetStringList(section.c_str(),native.c_str(),{prefix+(use_xinput?xinput_bindings[trigger]:sdl_bindings[trigger])});
					}
					const auto targets_key=native+"Binds";
					int first=-1,second=-1;
					const bool has_first=jadyx_settings.GetIntValue("Controls",(profile+"Target").c_str(),&first)&&first>=0&&first<=24;
					const bool has_second=jadyx_settings.GetIntValue("Controls",(profile+"Target2").c_str(),&second)&&second>=0&&second<=24;
					if(has_first||has_second){
						// Retain inherited targets when only one of the two profile fields is set.
						const auto old=s_base_settings_interface->GetStringValue(section.c_str(),targets_key.c_str(),"");
						std::vector<std::string> targets;
						size_t begin=0;
						while(begin<old.size()){
							const auto end=old.find('&',begin);
							auto part=old.substr(begin,end==std::string::npos?std::string::npos:end-begin);
							const auto left=part.find_first_not_of(" \t");
							if(left!=std::string::npos)targets.push_back(part.substr(left,part.find_last_not_of(" \t")-left+1));
							if(end==std::string::npos)break;
							begin=end+1;
						}
						targets.resize(std::max<size_t>(2,targets.size()));
						if(has_first)targets[0]=first==24?"":pad_keys[first];
						if(has_second)targets[1]=second==24?"":pad_keys[second];
						std::string binds;
						std::vector<std::string> seen;
						for(const auto& target:targets)if(!target.empty()&&std::find(seen.begin(),seen.end(),target)==seen.end()){
							if(!binds.empty())binds+=" & ";
							binds+=target;seen.push_back(target);
						}
						s_base_settings_interface->SetStringValue(section.c_str(),targets_key.c_str(),binds.c_str());
					}
					apply_int("Controls",(profile+"Frequency").c_str(),section.c_str(),(native+"Frequency").c_str(),0,120);
					apply_float("Controls",(profile+"Pressure").c_str(),section.c_str(),(native+"Pressure").c_str(),0,100,0.01f);
					apply_float("Controls",(profile+"Deadzone").c_str(),section.c_str(),(native+"Deadzone").c_str(),0,100,0.01f);
					apply_bool("Controls",(profile+"Toggle").c_str(),section.c_str(),(native+"Toggle").c_str());
				}
			}
			// Use only the frontend's fixed hotkey catalogue. The host reserves View+Menu.
			constexpr const char* hotkeys[]={"ToggleFrameLimit","ToggleTurbo","HoldTurbo","ToggleSlowMotion","IncreaseSpeed","DecreaseSpeed","PreviousSaveStateSlot","NextSaveStateSlot","SaveStateToSlot","LoadStateFromSlot","Mute","IncreaseVolume","DecreaseVolume","ReloadPatches","SwapMemCards","LoadBackupStateFromSlot","SaveStateAndSelectNextSlot","SelectNextSlotAndSaveState","SaveStateToSlot1","LoadStateFromSlot1","SaveStateToSlot2","LoadStateFromSlot2","SaveStateToSlot3","LoadStateFromSlot3","SaveStateToSlot4","LoadStateFromSlot4","SaveStateToSlot5","LoadStateFromSlot5","SaveStateToSlot6","LoadStateFromSlot6","SaveStateToSlot7","LoadStateFromSlot7","SaveStateToSlot8","LoadStateFromSlot8","SaveStateToSlot9","LoadStateFromSlot9","SaveStateToSlot10","LoadStateFromSlot10"};
			constexpr int chord_buttons[]={0,1,2,3,4,5,8,9,12,13,14,15};
			for(const char* key:hotkeys){
				int value;
				if(!jadyx_settings.GetIntValue("Hotkeys",key,&value)||value<0||value>36)continue;
				if(value==0){s_base_settings_interface->SetStringList("Hotkeys",key,{});continue;}
				// Xbox embedded mode deliberately does not create keyboard-only bindings.
				if(value<25||!source_enabled)continue;
				const auto prefix=fmt::format("{}-0/",use_xinput?"XInput":"SDL");
				const int button=chord_buttons[value-25];
				const auto binding=prefix+"Back & "+prefix+(use_xinput?xinput_bindings[button]:sdl_bindings[button]);
				s_base_settings_interface->SetStringList("Hotkeys",key,{binding});
			}

			// Apply exactly the native audio/USB descriptors exposed by the Arara
			// library catalogue. No persisted host setting is changed by this overlay.
			const auto decode_endpoint=[](const std::string& token,std::string& value){
				value.clear();if(token=="default")return true;
				if(token.empty()||token.size()>4096||token.size()%2)return false;
				const auto hex=[](char c)->int{return c>='0'&&c<='9'?c-'0':c>='a'&&c<='f'?c-'a'+10:-1;};
				for(size_t i=0;i<token.size();i+=2){
					const int a=hex(token[i]),b=hex(token[i+1]);if(a<0||b<0)return false;
					const unsigned char v=static_cast<unsigned char>(a*16+b);
					if(v<32||v==127)return false;value.push_back(static_cast<char>(v));
				}
				return MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,value.data(),static_cast<int>(value.size()),nullptr,0)>0;
			};
			const auto audio_backend=AudioStream::ParseBackendName(s_base_settings_interface->GetStringValue("SPU2/Output","Backend","Cubeb").c_str());
			if(audio_backend){
				const auto driver_token=jadyx_settings.GetStringValue("Audio","Driver","");
				const auto device_token=jadyx_settings.GetStringValue("Audio","Device","");
				if(!driver_token.empty()||!device_token.empty()){
					auto driver=s_base_settings_interface->GetStringValue("SPU2/Output","DriverName","");
					auto device=s_base_settings_interface->GetStringValue("SPU2/Output","DeviceName","");
					const auto drivers=AudioStream::GetDriverNames(*audio_backend);
					if(!driver_token.empty()){
						std::string chosen;
						if(decode_endpoint(driver_token,chosen)&&(chosen.empty()||std::any_of(drivers.begin(),drivers.end(),[&](const auto& d){return d.first==chosen;}))){
							if(driver!=chosen)device.clear();
							driver=std::move(chosen);
						}else{driver.clear();device.clear();}
					}
					if(!device_token.empty()){
						std::string chosen;
						const auto devices=AudioStream::GetOutputDevices(*audio_backend,driver.c_str());
						if(decode_endpoint(device_token,chosen)&&(chosen.empty()||std::any_of(devices.begin(),devices.end(),[&](const auto& d){return d.name==chosen;})))device=std::move(chosen);
						else device.clear();
					}
					if(*audio_backend!=AudioBackend::Cubeb){driver.clear();device.clear();}
					s_base_settings_interface->SetStringValue("SPU2/Output","DriverName",driver.c_str());
					s_base_settings_interface->SetStringValue("SPU2/Output","DeviceName",device.c_str());
				}
			}
			RegisterDevice::Register();
			for(unsigned port=0;port<USB::NUM_PORTS;++port){
				const auto section=USB::GetConfigSection(port);
				const auto prefix=fmt::format("USBPort{}",port+1);
				auto dev=USB::GetConfigDevice(*s_base_settings_interface,port);
				int type=USB::DeviceTypeNameToIndex(dev)+1,requested=-1;
				if(jadyx_settings.GetIntValue("USB",(prefix+"Type").c_str(),&requested)&&requested>=0&&requested<=18){
					const auto next=USB::DeviceTypeIndexToName(requested-1);
					if(dev!=next){
						USB::SetConfigDevice(*s_base_settings_interface,port,next);
						dev=next;USB::SetConfigSubType(*s_base_settings_interface,port,dev,0);
					}
					type=requested;
				}
				if(type<=0||type>18)continue;
				const auto subs=USB::GetDeviceSubtypes(dev);
				auto subtype=USB::GetConfigSubType(*s_base_settings_interface,port,dev);
				int sub=-1;
				if(jadyx_settings.GetIntValue("USB",(prefix+"Subtype").c_str(),&sub)&&sub>=0&&
					(subs.empty()?sub==0:static_cast<size_t>(sub)<subs.size()))subtype=static_cast<u32>(sub);
				if(subs.empty()?subtype!=0:subtype>=subs.size())subtype=0;
				USB::SetConfigSubType(*s_base_settings_interface,port,dev,subtype);
				for(const auto& setting:USB::GetDeviceSettings(dev,subtype)){
					const std::string_view name(setting.name);
					const auto key=USB::GetConfigSubKey(dev,name);
					const auto row=prefix+std::string(name);
					using T=SettingInfo::Type;
					if(setting.type==T::StringList&&setting.get_options){
						const auto token=jadyx_settings.GetStringValue("USB",row.c_str(),"");
						if(token.empty())continue;
						std::string chosen;const auto options=setting.get_options();
						if(decode_endpoint(token,chosen)&&(chosen.empty()||std::any_of(options.begin(),options.end(),[&](const auto& option){return option.first==chosen;})))
							s_base_settings_interface->SetStringValue(section.c_str(),key.c_str(),chosen.c_str());
					}else if(setting.type==T::Path&&dev==USB::DeviceTypeIndexToName(DEVTYPE_MSD)){
						const auto file=jadyx_settings.GetStringValue("USB",(prefix+"Image").c_str(),"");
						if(file.empty())continue;
						if(file.size()>200||file=="."||file.find("..")!=std::string::npos||file.find_first_of("/\\:<>\"|?*")!=std::string::npos||
							std::any_of(file.begin(),file.end(),[](unsigned char c){return c<32||c==127;}))continue;
						const auto path=Path::Combine(Path::Combine(EmuFolders::DataRoot,"usb-images"),file);
						if(FileSystem::FileExists(path.c_str()))s_base_settings_interface->SetStringValue(section.c_str(),key.c_str(),path.c_str());
					}else{
						int value=-1;if(!jadyx_settings.GetIntValue("USB",row.c_str(),&value))continue;
						if(setting.type==T::Boolean&&(value==0||value==1))
							s_base_settings_interface->SetBoolValue(section.c_str(),key.c_str(),value==1);
						else if((setting.type==T::Integer||setting.type==T::IntegerList)&&value>=setting.IntegerMinValue()&&value<=setting.IntegerMaxValue())
							s_base_settings_interface->SetIntValue(section.c_str(),key.c_str(),value);
						else if(setting.type==T::Float){
							float converted=static_cast<float>(value);
							if(name=="SteeringSmoothing"||name=="SteeringDeadzone"||name=="cursor_scale")converted*=0.01f;
							else if(name=="scale_x"||name=="scale_y")converted*=0.001f;
							if(converted>=setting.FloatMinValue()&&converted<=setting.FloatMaxValue())
								s_base_settings_interface->SetFloatValue(section.c_str(),key.c_str(),converted);
						}
					}
				}
				const auto bindings=USB::GetDeviceBindings(dev,subtype);
				for(size_t i=0;i<bindings.size()&&i<64;++i){
					const auto& bi=bindings[i];
					const auto identity=fmt::format("{}:{}:{}:",type,subtype,bi.name);
					const auto saved=jadyx_settings.GetStringValue("USBBindings",(prefix+"Binding"+std::to_string(i)).c_str(),"");
					if(!saved.starts_with(identity))continue;
					int choice=-1;const auto tail=std::string_view(saved).substr(identity.size());
					const auto parsed=std::from_chars(tail.data(),tail.data()+tail.size(),choice);
					if(parsed.ec!=std::errc{}||parsed.ptr!=tail.data()+tail.size())continue;
					const auto key=USB::GetConfigSubKey(dev,bi.name);
					if(choice==24){s_base_settings_interface->SetStringValue(section.c_str(),key.c_str(),"");continue;}
					if(!source_enabled)continue;
					using B=InputBindingInfo::Type;
					std::string binding;
					const auto device_prefix=fmt::format("{}-0/",use_xinput?"XInput":"SDL");
					if((bi.bind_type==B::Button||bi.bind_type==B::HalfAxis)&&choice>=0&&choice<24)
						binding=device_prefix+(use_xinput?xinput_bindings[choice]:sdl_bindings[choice]);
					else if(bi.bind_type==B::Axis&&(choice==6||choice==7))
						binding=device_prefix+(use_xinput?xinput_bindings[choice]:sdl_bindings[choice]);
					else if(bi.bind_type==B::Axis&&choice>=25&&choice<=28){
						constexpr const char* axes[]={"FullLeftX","FullLeftY","FullRightX","FullRightY"};
						binding=device_prefix+axes[choice-25];
					}else if(bi.bind_type==B::Motor&&(choice==29||choice==30))
						binding=device_prefix+(choice==29?"LargeMotor":"SmallMotor");
					if(!binding.empty())s_base_settings_interface->SetStringValue(section.c_str(),key.c_str(),binding.c_str());
				}
			}
			apply_bool("Network","Enabled","DEV9/Eth","EthEnable");
			apply_bool("Network","LogDHCP","DEV9/Eth","EthLogDHCP");
			apply_bool("Network","LogDNS","DEV9/Eth","EthLogDNS");
			for(unsigned dns=1;dns<=2;++dns){
				const auto key=fmt::format("DNS{}",dns);
				const auto mode=fmt::format("ModeDNS{}",dns);
				apply_choice("Network",mode.c_str(),"DEV9/Eth",mode.c_str(),{"Manual","Auto","Internal"});
				// Start from the inherited native address so individual octets can be overridden.
				auto inherited=s_base_settings_interface->GetStringValue("DEV9/Eth",key.c_str(),"0.0.0.0");
				std::array<int,4> octets{};
				if(std::sscanf(inherited.c_str(),"%d.%d.%d.%d",&octets[0],&octets[1],&octets[2],&octets[3])!=4 ||
				   std::any_of(octets.begin(),octets.end(),[](int n){return n<0||n>255;}))octets.fill(0);
				bool changed=false;
				for(unsigned i=0;i<4;++i){
					int value;
					if(jadyx_settings.GetIntValue("Network",fmt::format("{}Octet{}",key,i+1).c_str(),&value)&&value>=0&&value<=255){octets[i]=value;changed=true;}
				}
				if(changed)s_base_settings_interface->SetStringValue("DEV9/Eth",key.c_str(),fmt::format("{}.{}.{}.{}",octets[0],octets[1],octets[2],octets[3]).c_str());
			}

			const auto safe_name = [](const std::string& name) {
				return !name.empty() && name.size() <= 200 && name != "." &&
					name.find("..") == std::string::npos &&
					name.find_first_of("/\\:<>\"|?*\r\n") == std::string::npos &&
					std::none_of(name.begin(), name.end(), [](unsigned char c) { return c < 32; });
			};
			// The Arara library enumerates HDD images directly in LocalFolder.
			// An explicit invalid image must not silently mount or create another disk.
			int hdd_enabled=-1;
			const bool hdd_override=jadyx_settings.GetIntValue("Network","HddEnabled",&hdd_enabled) && (hdd_enabled==0||hdd_enabled==1);
			const auto hdd=jadyx_settings.GetStringValue("Network","HddFile","");
			if(hdd_override && hdd_enabled==0)s_base_settings_interface->SetBoolValue("DEV9/Hdd","HddEnable",false);
			if(!hdd.empty() || (hdd_override && hdd_enabled==1)){
				const auto choice=hdd.empty()?s_base_settings_interface->GetStringValue("DEV9/Hdd","HddFile",""):hdd;
				const auto disk=Path::Combine(EmuFolders::DataRoot,choice);
				const auto bytes=safe_name(choice) && choice.size()>4 && _stricmp(choice.c_str()+choice.size()-4,".raw")==0
					?FileSystem::GetPathFileSize(disk.c_str()):-1;
				if(bytes>0 && bytes%512==0){
					s_base_settings_interface->SetStringValue("DEV9/Hdd","HddFile",disk.c_str());
					if(hdd_override)s_base_settings_interface->SetBoolValue("DEV9/Hdd","HddEnable",hdd_enabled==1);
				}else{
					s_base_settings_interface->SetBoolValue("DEV9/Hdd","HddEnable",false);
					Console.Error("Jadyx: selected PS2 HDD is missing or invalid; HDD disabled for this session.");
				}
			}
			// The Portal imports into the AppContainer's native default folders.
			// A custom/USB folder is never changed or migrated implicitly.
			const auto local_folder = [&](const char* key, const char* folder) {
				const std::string configured = s_base_settings_interface->GetStringValue("Folders", key, folder);
				return configured == folder || configured == Path::Combine(EmuFolders::DataRoot, folder);
			};
			const std::string bios = jadyx_settings.GetStringValue("System", "BiosFile", "");
			if (safe_name(bios) && local_folder("Bios", "bios")) {
				const auto path = Path::Combine(Path::Combine(EmuFolders::DataRoot, "bios"), bios);
				u32 version, region;
				std::string description, zone;
				if (IsBIOS(path.c_str(), version, description, region, zone))
					s_base_settings_interface->SetStringValue("Filenames", "BIOS", bios.c_str());
				else Console.Error("Jadyx: selected PS2 BIOS failed native validation.");
			}
			apply_bool("Saves","FolderCardFilter","Jadyx","FolderCardFilter");
			// Eject on boot means no card inserted in that slot for this session.
			for(unsigned slot=0;slot<8;++slot){
				const auto key=slot<2?fmt::format("Slot{}",slot+1):fmt::format("Multitap{}_Slot{}",FileMcd_GetMtapPort(slot)+1,FileMcd_GetMtapSlot(slot)+1);
				if(jadyx_settings.GetIntValue("Saves",fmt::format("EjectSlot{}",slot+1).c_str(),&resolution)&&resolution==1)
					s_base_settings_interface->SetBoolValue("MemoryCards",(key+"_Enable").c_str(),false);
			}
			if (local_folder("MemoryCards", "memcards")) {
				const auto folder=Path::Combine(EmuFolders::DataRoot,"memcards");
				std::array<std::string,8> selected{}, original{}, native_keys{};
				for(unsigned slot=0;slot<8;++slot){
					native_keys[slot]=slot<2?fmt::format("Slot{}",slot+1):fmt::format("Multitap{}_Slot{}",FileMcd_GetMtapPort(slot)+1,FileMcd_GetMtapSlot(slot)+1);
					const auto filename_key=native_keys[slot]+"_Filename";
					original[slot]=s_base_settings_interface->GetStringValue("MemoryCards",filename_key.c_str(),FileMcd_GetDefaultName(slot).c_str());
					selected[slot]=original[slot];
					const auto choice=jadyx_settings.GetStringValue("Saves",fmt::format("Card{}File",slot+1).c_str(),"");
					if(safe_name(choice) && choice.size()>4){
						const auto ext=choice.c_str()+choice.size()-4;
						if(_stricmp(ext,".ps2")&&_stricmp(ext,".mcd")&&_stricmp(ext,".mc2")&&_stricmp(ext,".mcr")&&_stricmp(ext,".bin"))continue;
						const auto card=Path::Combine(folder,choice);
						const auto bytes=FileSystem::GetPathFileSize(card.c_str());
						constexpr s64 sizes[]={131072,8388608,16777216,33554432,67108864,8650752,17301504,34603008,69206016};
						if(std::find(std::begin(sizes),std::end(sizes),bytes)!=std::end(sizes) ||
						   (FileSystem::DirectoryExists(card.c_str())&&FileSystem::FileExists(Path::Combine(card,"_pcsx2_superblock").c_str())))
							selected[slot]=choice;
					}
				}
				if(jadyx_settings.GetBoolValue("Saves","SwapPrimaryCards",false))
					std::swap(selected[0],selected[1]);
				bool duplicate=false;
				for(unsigned i=0;i<8;++i)for(unsigned j=i+1;j<8;++j)
					if(!selected[i].empty() && _stricmp(selected[i].c_str(),selected[j].c_str())==0)duplicate=true;
				if(!duplicate){
					for(unsigned slot=0;slot<8;++slot)if(selected[slot]!=original[slot])
						s_base_settings_interface->SetStringValue("MemoryCards",(native_keys[slot]+"_Filename").c_str(),selected[slot].c_str());
				}else Console.Error("Jadyx: duplicate memory card selection ignored.");
			}

		}
	}

	VMManager::Internal::LoadStartupSettings();
	s_config_initialized = true;
	return true;
}

bool UWPHost::ConfirmSettingsReset()
{
	if (!s_dispatcher || s_window_closed.load(std::memory_order_acquire))
		return false;
	bool done = false;
	bool confirmed = false;
	QueueMessage("XBSX2",
		"Settings failed to load, or are the incorrect version. Clicking Yes will reset all settings to defaults. Do you want to continue?",
		{TRANSLATE_STR("Achievements", "Yes"), TRANSLATE_STR("Achievements", "No")}, 1, 1, [&done, &confirmed](s32 choice) {
			confirmed = choice == 0;
			done = true;
		});
	while (!done)
	{
		ProcessPendingEvents();
		if (!done)
			ProcessUIEvents();
	}
	return confirmed;
}

void Host::SetDefaultUISettings(SettingsInterface& si)
{
	si.SetStringValue("UI", "Language", UWPHost::GetDefaultLanguage());
	si.SetBoolValue("UI", "ConfirmShutdown", true);
	si.SetBoolValue("UI", "PauseOnFocusLoss", false);
	si.SetBoolValue("UI", "StartPaused", false);
	si.SetBoolValue("UI", "StartFullscreen", false);
	si.SetBoolValue("UI", "HideMouseCursor", false);
}

void UWPHost::SaveSettings()
{
	pxAssertRel(!s_dispatcher || s_dispatcher.HasThreadAccess(), "Saving should happen on the UI thread.");
	if (!s_config_initialized)
		return;
	s_settings_save_requested.store(false, std::memory_order_release);
	s_settings_save_time.reset();
	auto lock = Host::GetSettingsLock();
	Error error;
	// The native base file must not inherit one Jadyx game's overrides.
	if (s_hub_embedded.load(std::memory_order_acquire) && s_jadyx_settings_overlay)
		return;
	if (s_base_settings_interface && s_base_settings_interface->IsDirty() && !s_base_settings_interface->Save(&error))
		Console.ErrorFmt("Failed to save settings: {}", error.GetDescription());
}

void UWPHost::PollSettingsSave()
{
	const auto now = std::chrono::steady_clock::now();
	if (s_settings_save_requested.exchange(false, std::memory_order_acq_rel) && !s_settings_save_time)
		s_settings_save_time = now + std::chrono::seconds(1);
	if (s_settings_save_time && now >= s_settings_save_time.value())
		UWPHost::SaveSettings();
}

void Host::CommitBaseSettingChanges()
{
	s_settings_save_requested.store(true, std::memory_order_release);
}

bool Host::InBatchMode()
{
	return false;
}

bool Host::InNoGUIMode()
{
	return false;
}

void UWPHost::RunOnUIThread(std::function<void()> function)
{
	if (!s_dispatcher)
		return;
	const CoreUI::DispatchedHandler handler = [function = std::move(function)]() { function(); };
	winrt::Windows::Foundation::IAsyncAction action{nullptr};
	const HRESULT hr = UWP::GetABI(s_dispatcher)->RunAsync(static_cast<s32>(CoreUI::CoreDispatcherPriority::Normal), winrt::get_abi(handler), winrt::put_abi(action));
	if (FAILED(hr))
		Console.ErrorFmt("UWP: Failed to queue UI work: {}", Error::CreateHResult(hr).GetDescription());
}

void UWPHost::StartUITimer()
{
	const auto factory = winrt::try_get_activation_factory<SystemThreading::ThreadPoolTimer, SystemThreading::IThreadPoolTimerStatics>();
	if (!factory)
		return;
	const SystemThreading::TimerElapsedHandler handler = [dispatcher = s_dispatcher](const SystemThreading::ThreadPoolTimer&) {
		if (s_ui_wake_pending.exchange(true, std::memory_order_acq_rel))
			return;
		const CoreUI::DispatchedHandler wake = []() { s_ui_wake_pending.store(false, std::memory_order_release); };
		winrt::Windows::Foundation::IAsyncAction action{nullptr};
		if (FAILED(UWP::GetABI(dispatcher)->RunAsync(static_cast<s32>(CoreUI::CoreDispatcherPriority::Normal), winrt::get_abi(wake), winrt::put_abi(action))))
			s_ui_wake_pending.store(false, std::memory_order_release);
	};
	const auto period = std::chrono::duration_cast<winrt::Windows::Foundation::TimeSpan>(std::chrono::milliseconds(UI_THREAD_POLLING_INTERVAL));
	const HRESULT hr = UWP::GetABI(factory)->CreatePeriodicTimer(winrt::get_abi(handler), period.count(), winrt::put_abi(s_ui_timer));
	if (FAILED(hr))
		Console.ErrorFmt("UWP: Failed to create UI timer: {}", Error::CreateHResult(hr).GetDescription());
}

void UWPHost::ProcessUIEvents()
{
	if (s_dispatcher && s_ui_timer)
	{
		s_dispatcher.ProcessEvents(CoreUI::CoreProcessEventsOption::ProcessOneAndAllPending);
	}
	else
	{
		if (s_dispatcher)
			s_dispatcher.ProcessEvents(CoreUI::CoreProcessEventsOption::ProcessAllIfPresent);
		Threading::Sleep(UI_THREAD_POLLING_INTERVAL);
	}
}

bool Host::RequestResetSettings(bool folders, bool core, bool controllers, bool hotkeys, bool ui)
{
	RunOnCPUThread([folders, core, controllers, hotkeys, ui]() {
		{
			auto lock = Host::GetSettingsLock();
			VMManager::SetDefaultSettings(*s_base_settings_interface, folders, core, controllers, hotkeys, ui);
		}
		Host::CommitBaseSettingChanges();
		if (folders)
			VMManager::Internal::UpdateEmuFolders();
		VMManager::ApplySettings();
	});
	return true;
}

void UWPHost::QueueMessage(std::string_view title, std::string_view message, std::vector<std::string> buttons,
	u32 default_index, u32 cancel_index, std::function<void(s32)> callback)
{
	if (message.empty())
		return;
	std::lock_guard lock(s_message_mutex);
	s_messages.push_back({std::string(title), std::string(message), std::move(buttons), default_index, cancel_index,
		std::move(callback), s_vm_generation.load(std::memory_order_acquire)});
}

void UWPHost::DismissMessageDialog(s32 selection)
{
	auto callback = std::move(s_message_callback);
	s_message_dialog = nullptr;
	s_active_message = nullptr;
	s_message_commands.clear();
	if (callback)
		callback(selection);
}

void UWPHost::FinishShutdown(const std::shared_ptr<ShutdownRequest>& request, bool confirmed, bool save_state)
{
	if (s_shutdown_request != request)
		return;
	s_shutdown_request.reset();
	const auto thread = request->thread.lock();
	if (!thread || request->generation != s_vm_generation.load(std::memory_order_acquire) || !VMManager::HasValidVM())
		return;
	if (!confirmed)
	{
		if (request->was_running && VMManager::GetState() == VMState::Paused)
		{
			VMManager::SetPaused(false);
			thread->onApplicationStateChanged(s_window_active.load(std::memory_order_acquire));
		}
		return;
	}
	thread->shutdownVM(save_state);
	if (request->exit_application)
		thread->requestExit();
}

void UWPHost::ConfirmShutdown(const std::shared_ptr<ShutdownRequest>& request)
{
	if (s_shutdown_request != request)
		return;
	if (!request->allow_confirm || GSDumpReplayer::IsReplayingDump() || !Host::GetBoolSettingValue("UI", "ConfirmShutdown", true))
	{
		FinishShutdown(request, true, request->allow_save_state && request->default_save_state);
		return;
	}
	// Reuse Qt's existing shutdown dialog translations.
	std::vector<std::string> buttons;
	if (request->allow_save_state)
		buttons.emplace_back(TRANSLATE_STR("FullscreenUI", "Exit And Save State"));
	buttons.emplace_back(TRANSLATE_STR("FullscreenUI", "Exit Without Saving"));
	buttons.emplace_back(TRANSLATE_STR("QtHost", "Cancel"));
	const u32 cancel_index = static_cast<u32>(buttons.size() - 1);
	const u32 default_index = request->allow_save_state && !request->default_save_state ? 1 : 0;
	QueueMessage(TRANSLATE_STR("MainWindow", "Confirm Shutdown"), TRANSLATE_STR("MainWindow", "Are you sure you want to shut down the virtual machine?"), std::move(buttons),
		default_index, cancel_index, [request, cancel_index](s32 choice) {
			if (const auto thread = request->thread.lock())
			{
				thread->runOnCPUThread([request, cancel_index, choice]() {
					FinishShutdown(request, choice >= 0 && static_cast<u32>(choice) < cancel_index,
						request->allow_save_state && choice == 0);
				});
			}
		});
}

void UWPHost::RequestShutdown(bool allow_confirm, bool allow_save_state, bool default_save_state, bool exit_application)
{
	// The embedded frontend never owns application lifetime. A native exit
	// action stops the guest only; the hub will join the CPU thread itself.
	if (s_hub_embedded.load(std::memory_order_acquire))
		exit_application = false;
	const auto thread = GetEmuThread();
	if (!thread)
	{
		if (exit_application)
			s_exit_requested.store(true, std::memory_order_release);
		return;
	}
	thread->runOnCPUThread([weak_thread = std::weak_ptr<EmuThread>(thread), allow_confirm, allow_save_state, default_save_state, exit_application]() {
		const auto thread = weak_thread.lock();
		if (!thread)
			return;
		if (s_shutdown_request && allow_confirm)
		{
			s_shutdown_request->exit_application |= exit_application;
			return;
		}
		s_shutdown_request.reset();
		if (!VMManager::HasValidVM())
		{
			if (exit_application)
				thread->requestExit();
			return;
		}
		auto request = std::make_shared<ShutdownRequest>();
		request->thread = thread;
		request->generation = s_vm_generation.load(std::memory_order_acquire);
		request->was_running = VMManager::GetState() == VMState::Running;
		request->allow_confirm = allow_confirm;
		request->allow_save_state = allow_save_state && VMManager::GetDiscCRC() != 0 && !GSDumpReplayer::IsReplayingDump();
		request->default_save_state = default_save_state;
		request->exit_application = exit_application;
		s_shutdown_request = request;
		if (request->was_running)
			VMManager::SetPaused(true);
		if (allow_confirm && MemcardBusy::IsBusy() && !GSDumpReplayer::IsReplayingDump())
		{
			// Reuse Qt's translated warning and Yes/No labels.
			QueueMessage(TRANSLATE_STR("FullscreenUI", "WARNING: Memory Card Busy"), TRANSLATE_STR("FullscreenUI", "Your memory card is still saving data.\n\nWARNING: Shutting down now can IRREVERSIBLY CORRUPT YOUR MEMORY CARD.\n\nYou are strongly advised to select 'No' and let the save finish.\n\nDo you want to shutdown anyway and IRREVERSIBLY CORRUPT YOUR MEMORY CARD?"),
				{TRANSLATE_STR("Achievements", "Yes"), TRANSLATE_STR("Achievements", "No")}, 1, 1, [request](s32 choice) {
					if (const auto thread = request->thread.lock())
					{
						thread->runOnCPUThread([request, choice]() {
							if (choice == 0)
								ConfirmShutdown(request);
							else
								FinishShutdown(request, false, false);
						});
					}
				});
		}
		else
		{
			ConfirmShutdown(request);
		}
	});
}

void Host::ReportInfoAsync(const std::string_view title, const std::string_view message)
{
	if (!title.empty() && !message.empty())
		INFO_LOG("ReportInfoAsync: {}: {}", title, message);
	else if (!message.empty())
		INFO_LOG("ReportInfoAsync: {}", message);
	UWPHost::QueueMessage(title, message);
}

void Host::ReportErrorAsync(const std::string_view title, const std::string_view message)
{
	if (!title.empty() && !message.empty())
		ERROR_LOG("ReportErrorAsync: {}: {}", title, message);
	else if (!message.empty())
		ERROR_LOG("ReportErrorAsync: {}", message);
	UWPHost::QueueMessage(title, message);
}

void Host::OpenURL(const std::string_view url)
{
	UWPHost::RunOnUIThread([url = std::string(url)]() {
		winrt::Windows::System::Launcher::LaunchUriAsync(winrt::Windows::Foundation::Uri(winrt::to_hstring(url)));
	});
}

bool Host::CopyTextToClipboard(const std::string_view text)
{
	if (!s_clipboard_available.load(std::memory_order_acquire))
		return false;
	UWPHost::RunOnUIThread([text = std::string(text)]() {
		const auto factory = winrt::try_get_activation_factory<DataTransfer::DataPackage>();
		winrt::Windows::Foundation::IInspectable object{nullptr};
		if (!factory || FAILED(UWP::GetABI(factory)->ActivateInstance(winrt::put_abi(object))))
			return;
		const auto package = object.try_as<DataTransfer::IDataPackage>();
		if (!package)
			return;
		HRESULT hr = UWP::GetABI(package)->SetText(winrt::get_abi(winrt::to_hstring(text)));
		if (SUCCEEDED(hr))
			hr = UWP::GetABI(s_clipboard)->SetContent(winrt::get_abi(package));
		if (FAILED(hr))
		{
			Console.ErrorFmt("UWP: Failed to copy text: {}", Error::CreateHResult(hr).GetDescription());
			return;
		}
		s_clipboard_read = nullptr;
		s_clipboard_read_requested.store(true, std::memory_order_release);
		std::lock_guard lock(s_clipboard_mutex);
		s_clipboard_cache = text;
	});
	return true;
}

std::string Host::GetTextFromClipboard()
{
	s_clipboard_read_requested.store(true, std::memory_order_release);
	std::lock_guard lock(s_clipboard_mutex);
	return s_clipboard_cache;
}

void Host::BeginTextInput()
{
	UWPHost::RunOnUIThread([]() { ViewManagement::Core::CoreInputView::GetForCurrentView().TryShowPrimaryView(); });
}

void Host::EndTextInput()
{
	UWPHost::RunOnUIThread([]() { ViewManagement::Core::CoreInputView::GetForCurrentView().TryHide(); });
}

std::optional<WindowInfo> Host::GetTopLevelWindowInfo()
{
	return UWPHost::GetRenderWindowInfo();
}

void Host::OnInputDeviceConnected(const std::string_view identifier, const std::string_view device_name)
{
	if (VMManager::HasValidVM() || FullscreenUI::HasActiveWindow())
	{
		// Reuse Qt's translations for controller notifications.
		Host::AddIconOSDMessage(fmt::format("controller_connected_{}", identifier), ICON_FA_GAMEPAD,
			fmt::format(TRANSLATE_FS("QtHost", "Controller {} connected."), identifier),
			Host::OSD_INFO_DURATION);
	}
}

void Host::OnInputDeviceDisconnected(InputBindingKey key, const std::string_view identifier)
{
	if (VMManager::GetState() == VMState::Running &&
		Host::GetBoolSettingValue("UI", "PauseOnControllerDisconnection", false) &&
		InputManager::HasAnyBindingsForSource(key))
	{
		// Reuse Qt's translations for controller notifications.
		std::string message = fmt::format(TRANSLATE_FS("QtHost", "System paused because controller {} was disconnected."), identifier);
		Host::RunOnCPUThread([message]() { VMManager::SetPaused(true); });
		Host::AddIconOSDMessage(fmt::format("controller_connected_{}", identifier), ICON_FA_GAMEPAD, std::move(message),
			Host::OSD_WARNING_DURATION);
	}
	else if (VMManager::HasValidVM() || FullscreenUI::HasActiveWindow())
	{
		Host::AddIconOSDMessage(fmt::format("controller_connected_{}", identifier), ICON_FA_GAMEPAD,
			fmt::format(TRANSLATE_FS("QtHost", "Controller {} disconnected."), identifier),
			Host::OSD_INFO_DURATION);
	}
}

void UWPHost::UpdateMouseMode()
{
	if (!s_window)
		return;
	const bool running = VMManager::GetState() == VMState::Running;
	const bool allow_relative = running && s_window_active && !ImGuiManager::WantsMouseInput();
	const bool relative = s_mouse_device && allow_relative &&
	                      (s_requested_relative_mouse_mode || s_mouse_lock.load(std::memory_order_acquire));
	const bool hide_cursor = s_window_active && (relative ||
													(s_requested_hide_cursor && !s_requested_relative_mouse_mode) ||
													(running && s_fullscreen.load(std::memory_order_acquire) && s_hide_mouse_cursor.load(std::memory_order_acquire)));
	if (s_cursor_hidden != hide_cursor)
	{
		if (SUCCEEDED(UWP::GetABI(s_window)->put_PointerCursor(hide_cursor ? nullptr : winrt::get_abi(s_default_cursor))))
			s_cursor_hidden = hide_cursor;
	}
	s_relative_mouse_mode.store(relative && s_cursor_hidden, std::memory_order_release);
}

void Host::SetMouseMode(bool relative, bool hide_cursor)
{
	UWPHost::RunOnUIThread([relative, hide_cursor]() {
		s_requested_relative_mouse_mode = relative;
		s_requested_hide_cursor = hide_cursor;
		UWPHost::UpdateMouseMode();
	});
}

void Host::SetMouseLock(bool state)
{
	RunOnCPUThread([state]() {
		SetBaseBoolSettingValue("EmuCore", "EnableMouseLock", state);
		CommitBaseSettingChanges();
		s_mouse_lock.store(state, std::memory_order_release);
	});
}

bool UWPHost::IsRelativeMouseMode()
{
	return s_relative_mouse_mode.load(std::memory_order_acquire);
}

std::unique_ptr<ProgressCallback> Host::CreateHostProgressCallback()
{
	return ProgressCallback::CreateNullProgressCallback();
}

//////////////////////////////////////////////////////////////////////////
// Hotkeys
//////////////////////////////////////////////////////////////////////////

BEGIN_HOTKEY_LIST(g_host_hotkeys)
END_HOTKEY_LIST()

//////////////////////////////////////////////////////////////////////////
// Interface Stuff
//////////////////////////////////////////////////////////////////////////

std::shared_ptr<EmuThread> UWPHost::GetEmuThread()
{
	return s_emu_thread.load(std::memory_order_acquire);
}

void UWPHost::RefreshGameList(bool invalidate_cache)
{
	std::lock_guard lock(s_gamescan_mutex);
	s_gamescan_pending = true;
	s_gamescan_invalidate_cache |= invalidate_cache;
}

void UWPHost::EnableGameListRefresh(bool enabled)
{
	std::lock_guard lock(s_gamescan_mutex);
	s_gamescan_enabled = enabled;
}

void UWPHost::PollGameListRefresh()
{
	std::lock_guard lock(s_gamescan_mutex);
	if (!s_gamescan_enabled || !s_cpu_thread_initialized.load(std::memory_order_acquire) || s_exit_requested.load(std::memory_order_acquire) || VMManager::GetState() != VMState::Shutdown || !s_gamescan_pending ||
		s_gamescan_active.load(std::memory_order_acquire))
		return;
	if (s_gamescanner_thread.Joinable())
		s_gamescanner_thread.Join();

	const bool invalidate_cache = std::exchange(s_gamescan_invalidate_cache, false);
	s_gamescan_pending = false;
	s_gamescan_progress = std::make_unique<GameListProgressCallback>();
	s_gamescan_active.store(true, std::memory_order_release);
	if (!s_gamescanner_thread.Start([invalidate_cache, progress = s_gamescan_progress.get()]() {
			GameList::Refresh(invalidate_cache, false, progress);
			s_gamescan_active.store(false, std::memory_order_release);
		}))
	{
		s_gamescan_active.store(false, std::memory_order_release);
		s_gamescan_progress.reset();
		Console.Error("UWP: Failed to start game list refresh thread.");
	}
}

void UWPHost::CancelGameListRefresh()
{
	std::lock_guard lock(s_gamescan_mutex);
	s_gamescan_enabled = false;
	// An interrupted scan can leave the list incomplete. Refresh it again after the VM stops.
	s_gamescan_pending |= s_gamescan_active.load(std::memory_order_acquire);
	if (s_gamescan_progress)
		s_gamescan_progress->Cancel();
	if (s_gamescanner_thread.Joinable())
		s_gamescanner_thread.Join();
	s_gamescan_progress.reset();
}

void UWPHost::ResizeDisplayWindow(s32 width, s32 height)
{
	// The Hub controls the XAML layout; don't resize its application view.
	if (s_hub_embedded.load(std::memory_order_acquire) || width <= 0 || height <= 0)
		return;
	UWPHost::RunOnUIThread([width, height]() {
		const auto view = s_application_view.try_as<ViewManagement::IApplicationView3>();
		if (!view)
			return;
		const float scale = UWPHost::GetDisplayScale();
		bool resized = false;
		const HRESULT hr = UWP::GetABI(view)->TryResizeView(
			{static_cast<float>(width) / scale, static_cast<float>(height) / scale}, &resized);
		if (FAILED(hr))
			Console.ErrorFmt("UWP: Failed to resize window: {}", Error::CreateHResult(hr).GetDescription());
	});
}

void UWPHost::SetFullscreen(bool enabled)
{
	if (s_hub_embedded.load(std::memory_order_acquire))
		return; // The existing Hub panel is already the presentation surface.
	UWPHost::RunOnUIThread([enabled]() {
		const auto view = s_application_view.try_as<ViewManagement::IApplicationView3>();
		if (!view)
			return;
		bool entered = false;
		const HRESULT hr = enabled ? UWP::GetABI(view)->TryEnterFullScreenMode(&entered) : UWP::GetABI(view)->ExitFullScreenMode();
		if (FAILED(hr))
			Console.ErrorFmt("UWP: Failed to change fullscreen mode: {}", Error::CreateHResult(hr).GetDescription());
		UWPHost::UpdateWindowSize();
	});
}

void UWPHost::GetMaxOutputResolution(u32* width, u32* height)
{
	*width = 1920;
	*height = 1080;

	GAMING_DEVICE_MODEL_INFORMATION info = {};
	GetGamingDeviceModelInformation(&info);

	if (info.vendorId == GAMING_DEVICE_VENDOR_ID_MICROSOFT)
	{
		switch (info.deviceId)
		{
			// The Xbox One S can output to 4K but I don't have one to test on so we'll limit it to 1080p like the original Xbox One.
			case GAMING_DEVICE_DEVICE_ID_XBOX_ONE:
			case GAMING_DEVICE_DEVICE_ID_XBOX_ONE_S:
				*width = 1920;
				*height = 1080;
				break;

			// The Series S can output to 4K but if you try to make a 4K Swap Chain the application will crash,
			// so we limit it to 1440p.
			case GAMING_DEVICE_DEVICE_ID_XBOX_SERIES_S:
				*width = 2560;
				*height = 1440;
				break;

			case GAMING_DEVICE_DEVICE_ID_XBOX_ONE_X:
			case GAMING_DEVICE_DEVICE_ID_XBOX_ONE_X_DEVKIT:
			case GAMING_DEVICE_DEVICE_ID_XBOX_SERIES_X:
			case GAMING_DEVICE_DEVICE_ID_XBOX_SERIES_X_DEVKIT:
			default:
				*width = 3840;
				*height = 2160;
				break;
		}
	}
}

float UWPHost::GetDisplayScale()
{
	const auto info = Display::DisplayInformation::GetForCurrentView();
	const float scale = info ? static_cast<float>(info.RawPixelsPerViewPixel()) : 1.0f;
	return std::isfinite(scale) && scale > 0.0f ? scale : 1.0f;
}

bool UWPHost::SetXamlSwapChainPanel(void* abi,u32 width,u32 height)
{
 if (!abi || width < 64 || height < 64 || width > 4096 || height > 4096 ||
     !s_window || !s_dispatcher || !s_dispatcher.HasThreadAccess())
  return false;
 winrt::com_ptr<ISwapChainPanelNative> panel;
 const HRESULT hr = reinterpret_cast<IUnknown*>(abi)->QueryInterface(
     __uuidof(ISwapChainPanelNative), panel.put_void());
 if (FAILED(hr) || !panel)
 {
  // Jadyx is a native CoreApplication, not a XAML app. Accept only the
  // actual CoreWindow of this UI thread, never an arbitrary IUnknown.
  winrt::com_ptr<IUnknown> supplied_identity;
  winrt::com_ptr<IUnknown> window_identity;
  const auto supplied = reinterpret_cast<IUnknown*>(abi);
  const auto current = reinterpret_cast<IUnknown*>(winrt::get_abi(s_window));
  if (FAILED(supplied->QueryInterface(__uuidof(IUnknown), supplied_identity.put_void())) ||
      FAILED(current->QueryInterface(__uuidof(IUnknown), window_identity.put_void())) ||
      !supplied_identity || supplied_identity.get() != window_identity.get())
   return false;
  panel = nullptr;
 }
 // With no panel, the existing DX11/DX12 CoreWindow swap-chain path is used.
 s_hub_xaml_panel = std::move(panel);
 s_hub_panel_width = width;
 s_hub_panel_height = height;
 s_hub_embedded.store(true, std::memory_order_release);
 // The standalone XBSX2 app subscribes to CoreWindow keyboard events in
 // main.cpp. Embedded mode excludes main.cpp and would otherwise drop every
 // host keyboard/gamepad-key event. Forward only while a PS2 VM exists.
 // Let the Hub own GamepadB/Escape for its unified save-and-return action.
 if (!s_hub_keyboard_bound)
 {
  s_hub_key_down_token = s_window.KeyDown([](const auto&, const CoreUI::KeyEventArgs& args) {
   if (!VMManager::HasValidVM() || args.KeyStatus().WasKeyDown)
    return;
   const u32 key = static_cast<u32>(args.VirtualKey());
   if (args.VirtualKey() == winrt::Windows::System::VirtualKey::GamepadB ||
       args.VirtualKey() == winrt::Windows::System::VirtualKey::Escape ||
       !UWPKeyboard::IsValidKey(key))
    return;
   Host::RunOnCPUThread([key]() {
    InputManager::InvokeEvents(InputManager::MakeHostKeyboardKey(key), 1.0f);
   });
  });
  s_hub_key_up_token = s_window.KeyUp([](const auto&, const CoreUI::KeyEventArgs& args) {
   if (!VMManager::HasValidVM())
    return;
   const u32 key = static_cast<u32>(args.VirtualKey());
   if (args.VirtualKey() == winrt::Windows::System::VirtualKey::GamepadB ||
       args.VirtualKey() == winrt::Windows::System::VirtualKey::Escape ||
       !UWPKeyboard::IsValidKey(key))
    return;
   Host::RunOnCPUThread([key]() {
    InputManager::InvokeEvents(InputManager::MakeHostKeyboardKey(key), 0.0f);
   });
  });
  s_hub_keyboard_bound = true;
 }
 UpdateWindowSize();
 return true;
}

bool UWPHost::AttachXamlSwapChain(IDXGISwapChain1* chain)
{
 if (!chain || !s_hub_xaml_panel || !s_dispatcher)
  return false;
 const auto panel = s_hub_xaml_panel;
 if (s_dispatcher.HasThreadAccess())
  return SUCCEEDED(panel->SetSwapChain(chain));

 // D3D11/D3D12 create their swap chain on the GS thread. SetSwapChain
 // must execute on the XAML dispatcher; never block the UI thread itself.
 auto completion = std::make_shared<std::promise<HRESULT>>();
 auto result = completion->get_future();
 winrt::com_ptr<IDXGISwapChain1> keep_alive;
 keep_alive.copy_from(chain);
 try
 {
  s_dispatcher.RunAsync(CoreUI::CoreDispatcherPriority::High,
   [panel,keep_alive,completion]() {
    completion->set_value(panel->SetSwapChain(keep_alive.get()));
   });
  return result.wait_for(std::chrono::seconds(5))==std::future_status::ready &&
         SUCCEEDED(result.get());
 }
 catch (...)
 {
  return false;
 }
}

void UWPHost::SetWindow(const CoreUI::CoreWindow& window)
{
	s_window = window;
	s_dispatcher = window.Dispatcher();
	StartUITimer();
	s_display_information = Display::DisplayInformation::GetForCurrentView();
	if (s_display_information)
	{
		const winrt::Windows::Foundation::TypedEventHandler<Display::DisplayInformation, winrt::Windows::Foundation::IInspectable> handler =
			[](auto&&, auto&&) { UpdateWindowSize(); };
		s_dpi_changed_registered = SUCCEEDED(UWP::GetABI(s_display_information)->add_DpiChanged(winrt::get_abi(handler), &s_dpi_changed_token));
	}
	UWP::GetABI(window)->get_PointerCursor(winrt::put_abi(s_default_cursor));
	s_window_activated = window.Activated(winrt::auto_revoke, [](auto&&, const CoreUI::WindowActivatedEventArgs& args) {
		s_window_active = args.WindowActivationState() != CoreUI::CoreWindowActivationState::Deactivated;
		if (s_window_active)
			s_clipboard_read_requested.store(true, std::memory_order_release);
		if (const auto thread = GetEmuThread())
			thread->onApplicationStateChanged(s_window_active);
		UpdateMouseMode();
	});
	s_window_closed_event = window.Closed(winrt::auto_revoke, [](auto&&, auto&&) { s_window_closed.store(true, std::memory_order_release); });

	if (const auto factory = winrt::try_get_activation_factory<ViewManagement::ApplicationView, ViewManagement::IApplicationViewStatics2>())
		UWP::GetABI(factory)->GetForCurrentView(winrt::put_abi(s_application_view));

	if (const auto factory = winrt::try_get_activation_factory<DeviceInput::MouseDevice, DeviceInput::IMouseDeviceStatics>())
		UWP::GetABI(factory)->GetForCurrentView(winrt::put_abi(s_mouse_device));
	if (s_mouse_device)
	{
		const winrt::Windows::Foundation::TypedEventHandler<DeviceInput::MouseDevice, DeviceInput::MouseEventArgs> handler =
			[](const DeviceInput::MouseDevice&, const DeviceInput::MouseEventArgs& args) {
				if (!s_relative_mouse_mode.load(std::memory_order_acquire))
					return;
				const auto delta = args.MouseDelta();
				Host::RunOnCPUThread([delta]() {
					InputManager::UpdatePointerRelativeDelta(0, InputPointerAxis::X, static_cast<float>(delta.X));
					InputManager::UpdatePointerRelativeDelta(0, InputPointerAxis::Y, static_cast<float>(delta.Y));
				});
			};
		if (FAILED(UWP::GetABI(s_mouse_device)->add_MouseMoved(winrt::get_abi(handler), &s_mouse_moved_token)))
			s_mouse_device = nullptr;
	}

	InitializeClipboard();
	UpdateWindowSize();
}

void UWPHost::UpdateWindowSize()
{
	if (!s_window)
		return;
	if (s_application_view)
	{
		const auto view = s_application_view.try_as<ViewManagement::IApplicationView3>();
		bool fullscreen = false;
		if (view && SUCCEEDED(UWP::GetABI(view)->get_IsFullScreenMode(&fullscreen)))
			s_fullscreen.store(fullscreen, std::memory_order_release);
	}

	u32 max_width, max_height;
	GetMaxOutputResolution(&max_width, &max_height);

	WindowInfo wi;
	wi.type = WindowInfo::Type::WinRT;
	wi.surface_handle = winrt::get_abi(s_window);
	if (s_hub_xaml_panel)
	{
		wi.surface_handle = s_hub_xaml_panel.get();
		wi.xaml_swapchain_panel = true;
		wi.surface_width = s_hub_panel_width;
		wi.surface_height = s_hub_panel_height;
	}
	wi.surface_refresh_rate = 60.0f;
	wi.surface_scale = GetDisplayScale();

	// View WinRT APIs must go on the UI thread.
	if (winrt::try_get_activation_factory<Display::Core::HdmiDisplayInformation>())
	{
		const auto display = Display::Core::HdmiDisplayInformation::GetForCurrentView();
		if (display)
		{
			const auto mode = display.GetCurrentDisplayMode();
			if (mode)
			{
				wi.surface_width = mode.ResolutionWidthInRawPixels();
				wi.surface_height = mode.ResolutionHeightInRawPixels();
				wi.surface_refresh_rate = static_cast<float>(mode.RefreshRate());
			}
		}
	}
	if (wi.surface_width == 0 || wi.surface_height == 0)
	{
		const auto bounds = s_window.Bounds();
		wi.surface_width = static_cast<u32>(std::round(bounds.Width * wi.surface_scale));
		wi.surface_height = static_cast<u32>(std::round(bounds.Height * wi.surface_scale));
	}
	if (wi.surface_width == 0 || wi.surface_height == 0)
	{
		std::lock_guard lock(s_window_info_mutex);
		if (s_window_info.type != WindowInfo::Type::Surfaceless)
			return;
		wi.surface_width = max_width;
		wi.surface_height = max_height;
	}

	// In embedded mode the host chooses the swap-chain dimensions for either
	// a XAML panel or the native CoreWindow; standalone still uses HDMI mode.
	if (s_hub_embedded.load(std::memory_order_acquire))
	{
		wi.surface_width = s_hub_panel_width;
		wi.surface_height = s_hub_panel_height;
	}
	wi.surface_width = std::min(wi.surface_width, max_width);
	wi.surface_height = std::min(wi.surface_height, max_height);
	if (wi.surface_refresh_rate <= 0.0f)
		wi.surface_refresh_rate = 60.0f;

	{
		std::lock_guard lock(s_window_info_mutex);
		s_window_info = wi;
	}
	Console.WriteLnFmt("UWP: Using output resolution {}x{} at {} Hz", wi.surface_width, wi.surface_height, wi.surface_refresh_rate);

	if (const auto thread = GetEmuThread(); thread && thread->isRunning())
		thread->onDisplayWindowResized(wi.surface_width, wi.surface_height, wi.surface_scale);
}

std::optional<WindowInfo> UWPHost::GetRenderWindowInfo()
{
	std::lock_guard lock(s_window_info_mutex);
	if (s_window_info.type == WindowInfo::Type::Surfaceless)
		return std::nullopt;
	return s_window_info;
}

void UWPHost::InitializeClipboard()
{
	s_clipboard = winrt::try_get_activation_factory<DataTransfer::Clipboard, DataTransfer::IClipboardStatics>();
	if (s_clipboard)
	{
		const winrt::Windows::Foundation::EventHandler<winrt::Windows::Foundation::IInspectable> handler =
			[](auto&&, auto&&) { s_clipboard_read_requested.store(true, std::memory_order_release); };
		s_clipboard_changed_registered = SUCCEEDED(UWP::GetABI(s_clipboard)->add_ContentChanged(winrt::get_abi(handler), &s_clipboard_changed_token));
		s_clipboard_available.store(true, std::memory_order_release);
		s_clipboard_read_requested.store(true, std::memory_order_release);
	}
}

void UWPHost::PollClipboard()
{
	if (!s_clipboard)
		return;
	if (s_clipboard_read)
	{
		if (UWP::IsAsyncOperationPending(s_clipboard_read))
			return;
		winrt::hstring text;
		const HRESULT hr = UWP::GetABI(s_clipboard_read)->GetResults(winrt::put_abi(text));
		{
			std::lock_guard lock(s_clipboard_mutex);
			s_clipboard_cache = SUCCEEDED(hr) ? winrt::to_string(text) : std::string();
		}
		s_clipboard_read = nullptr;
	}
	if (!s_clipboard_read_requested.exchange(false, std::memory_order_acq_rel))
		return;

	DataTransfer::DataPackageView content{nullptr};
	bool contains_text = false;
	if (SUCCEEDED(UWP::GetABI(s_clipboard)->GetContent(winrt::put_abi(content))) && content &&
		SUCCEEDED(UWP::GetABI(content)->Contains(winrt::get_abi(winrt::hstring(L"Text")), &contains_text)) && contains_text)
	{
		if (FAILED(UWP::GetABI(content)->GetTextAsync(winrt::put_abi(s_clipboard_read))))
		{
			std::lock_guard lock(s_clipboard_mutex);
			s_clipboard_cache.clear();
		}
	}
	else
	{
		std::lock_guard lock(s_clipboard_mutex);
		s_clipboard_cache.clear();
	}
}

bool UWPHost::ProcessPendingEvents()
{
	PollGameListRefresh();
	PollSettingsSave();
	PollClipboard();
	UpdateMouseMode();
	if (s_window_closed.load(std::memory_order_acquire))
	{
		if (s_message_dialog)
		{
			const auto info = s_message_dialog.try_as<winrt::Windows::Foundation::IAsyncInfo>();
			if (info)
				UWP::GetABI(info)->Cancel();
		}
		DismissMessageDialog(-1);
		std::deque<MessageDialogRequest> pending;
		{
			std::lock_guard lock(s_message_mutex);
			pending.swap(s_messages);
		}
		for (auto& message : pending)
		{
			if (message.callback)
				message.callback(-1);
		}
		return false;
	}
	if (s_message_callback && s_message_dialog && (s_exit_requested.load(std::memory_order_acquire) || s_message_vm_generation != s_vm_generation.load(std::memory_order_acquire)))
	{
		const auto info = s_message_dialog.try_as<winrt::Windows::Foundation::IAsyncInfo>();
		if (info)
			UWP::GetABI(info)->Cancel();
		DismissMessageDialog(-1);
	}

	if (s_message_dialog)
	{
		if (UWP::IsAsyncOperationPending(s_message_dialog))
			return true;
		Popups::IUICommand command{nullptr};
		const HRESULT hr = UWP::GetABI(s_message_dialog)->GetResults(winrt::put_abi(command));
		s32 selection = -1;
		if (SUCCEEDED(hr))
		{
			for (size_t i = 0; i < s_message_commands.size(); i++)
			{
				if (command == s_message_commands[i])
				{
					selection = static_cast<s32>(i);
					break;
				}
			}
		}
		else
		{
			Console.ErrorFmt("UWP: Message dialog failed: {}", Error::CreateHResult(hr).GetDescription());
		}
		DismissMessageDialog(selection);
	}
	MessageDialogRequest message;
	{
		std::lock_guard lock(s_message_mutex);
		if (s_messages.empty())
			return false;
		bool visible = false;
		if (s_window && SUCCEEDED(UWP::GetABI(s_window)->get_Visible(&visible)) && !visible)
			return true;
		message = std::move(s_messages.front());
		s_messages.pop_front();
	}
	if (message.callback && (s_exit_requested.load(std::memory_order_acquire) ||
								message.vm_generation != s_vm_generation.load(std::memory_order_acquire)))
	{
		message.callback(-1);
		return true;
	}
	s_message_callback = std::move(message.callback);
	s_message_vm_generation = message.vm_generation;

	const auto factory = winrt::try_get_activation_factory<Popups::MessageDialog, Popups::IMessageDialogFactory>();
	HRESULT hr = E_NOTIMPL;
	if (factory)
	{
		hr = UWP::GetABI(factory)->CreateWithTitle(winrt::get_abi(winrt::to_hstring(message.message)),
			winrt::get_abi(winrt::to_hstring(message.title)), winrt::put_abi(s_active_message));
		if (SUCCEEDED(hr) && !message.buttons.empty())
		{
			const auto command_factory = winrt::try_get_activation_factory<Popups::UICommand, Popups::IUICommandFactory>();
			winrt::Windows::Foundation::Collections::IVector<Popups::IUICommand> commands{nullptr};
			hr = command_factory ? UWP::GetABI(s_active_message)->get_Commands(winrt::put_abi(commands)) : E_NOTIMPL;
			for (const std::string& label : message.buttons)
			{
				if (FAILED(hr))
					break;
				Popups::IUICommand command{nullptr};
				hr = UWP::GetABI(command_factory)->Create(winrt::get_abi(winrt::to_hstring(label)), winrt::put_abi(command));
				if (SUCCEEDED(hr))
					hr = UWP::GetABI(commands)->Append(winrt::get_abi(command));
				if (SUCCEEDED(hr))
					s_message_commands.push_back(std::move(command));
			}
			if (SUCCEEDED(hr))
				hr = UWP::GetABI(s_active_message)->put_DefaultCommandIndex(message.default_index);
			if (SUCCEEDED(hr))
				hr = UWP::GetABI(s_active_message)->put_CancelCommandIndex(message.cancel_index);
		}
		if (SUCCEEDED(hr))
			hr = UWP::GetABI(s_active_message)->ShowAsync(winrt::put_abi(s_message_dialog));
	}
	if (FAILED(hr))
	{
		Console.ErrorFmt("UWP: Failed to show message dialog: {}", Error::CreateHResult(hr).GetDescription());
		DismissMessageDialog(-1);
	}
	return true;
}

bool UWPHost::Shutdown()
{
	OutputDebugStringA("PS2 teardown: joining CPU/GS/save workers\n");
	if (!EmuThread::stop())
		return false;
	OutputDebugStringA("PS2 teardown: CPU joined; releasing UI bindings\n");
	CancelGameListRefresh();
	s_shutdown_request.reset();
	// Ensure config is written. Prevents destruction order issues.
	SaveSettings();
	// The Hub keeps this CoreWindow alive across different engines.
	s_window_activated.revoke();
	s_window_closed_event.revoke();
	if (s_window && s_hub_keyboard_bound)
	{
		s_window.KeyDown(s_hub_key_down_token);
		s_window.KeyUp(s_hub_key_up_token);
		s_hub_keyboard_bound = false;
	}
	if (s_window && s_cursor_hidden)
		UWP::GetABI(s_window)->put_PointerCursor(winrt::get_abi(s_default_cursor));
	s_cursor_hidden = false;
	s_requested_hide_cursor = s_requested_relative_mouse_mode = false;
	s_relative_mouse_mode.store(false, std::memory_order_release);
	s_hub_xaml_panel = nullptr;
	s_hub_boot_state.store(EmbeddedBootState::Idle, std::memory_order_release);
	s_hub_embedded.store(false, std::memory_order_release);
	if (s_mouse_device)
		UWP::GetABI(s_mouse_device)->remove_MouseMoved(s_mouse_moved_token);
	s_mouse_device = nullptr;
	s_default_cursor = nullptr;
	s_application_view = nullptr;
	if (s_clipboard_changed_registered)
		UWP::GetABI(s_clipboard)->remove_ContentChanged(s_clipboard_changed_token);
	s_clipboard_changed_registered = false;
	s_clipboard_available.store(false, std::memory_order_release);
	s_clipboard_read = nullptr;
	s_clipboard = nullptr;
	if (s_dpi_changed_registered)
		UWP::GetABI(s_display_information)->remove_DpiChanged(s_dpi_changed_token);
	s_dpi_changed_registered = false;
	s_display_information = nullptr;
	if (s_ui_timer)
		UWP::GetABI(s_ui_timer)->Cancel();
	s_ui_timer = nullptr;
	std::lock_guard lock(s_window_info_mutex);
	s_window_info = {};
	s_dispatcher = nullptr;
	s_window = nullptr;
	OutputDebugStringA("PS2 teardown: UI bindings released\n");
	return true;
}
