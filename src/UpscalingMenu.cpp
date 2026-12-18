#include "XeSS.h"
#include "UpscalingMenu.h"
#include "DX12SwapChain.h"
#ifdef UPSCALING_NR_CAPTURE
#include "NRDiagnosticCapture.h"
#endif

#include "F4SEMenuFramework.h"
#include <atomic>
#include "Streamline.h"
#include "Upscaling.h"

#include <array>
#include <mutex>
#include <optional>

namespace
{
	using Settings = Upscaling::Settings;

	std::mutex g_stateMutex;
	Settings g_editSettings;
	bool g_editInitialized = false;
	bool g_dirty = false;
	bool g_registered = false;
	std::int64_t g_menuEventHandle = -1;
	std::int64_t g_dlssNRHotkeyHandle = -1;
	bool g_dlssNRHotkeyCapturing = false;
	std::array<bool, 256> g_dlssNRHotkeyPreviousState{};
	constexpr auto kDLSSNRHotkeyID = "Upscaling.ToggleDLSSNR";

	std::string GetHotkeyKeyName(unsigned int a_code)
	{
		if (a_code == 0) {
			return "Unbound";
		}

		switch (a_code) {
		case 256:
			return "Left Mouse";
		case 257:
			return "Right Mouse";
		case 258:
			return "Middle Mouse";
		case 259:
			return "Mouse X1";
		case 260:
			return "Mouse X2";
		default:
			break;
		}

		// GetKeyNameText expects the scan code in bits 16-23 and the extended
		// flag in bit 24. Framework DIK codes encode that flag as bit 0x80.
		LONG keyData = static_cast<LONG>((a_code & 0x7F) << 16);
		if ((a_code & 0x80) != 0) {
			keyData |= 1 << 24;
		}

		char name[64]{};
		if (::GetKeyNameTextA(keyData, name, static_cast<int>(std::size(name))) > 0) {
			return name;
		}
		return std::format("Key 0x{:02X}", a_code);
	}

	unsigned int VirtualKeyToFrameworkHotkeyCode(int a_virtualKey)
	{
		// The framework uses the F4SE mouse-button range alongside DIK keyboard
		// scan codes.
		switch (a_virtualKey) {
		case VK_LBUTTON:
			return 256;
		case VK_RBUTTON:
			return 257;
		case VK_MBUTTON:
			return 258;
		case VK_XBUTTON1:
			return 259;
		case VK_XBUTTON2:
			return 260;
		default:
			break;
		}

		auto scanCode = ::MapVirtualKeyA(static_cast<UINT>(a_virtualKey), MAPVK_VK_TO_VSC);
		if (scanCode == 0) {
			return 0;
		}

		// DirectInput folds the E0 extended-key prefix into bit 0x80.
		switch (a_virtualKey) {
		case VK_LEFT:
		case VK_UP:
		case VK_RIGHT:
		case VK_DOWN:
		case VK_PRIOR:
		case VK_NEXT:
		case VK_END:
		case VK_HOME:
		case VK_INSERT:
		case VK_DELETE:
		case VK_DIVIDE:
		case VK_NUMLOCK:
		case VK_RCONTROL:
		case VK_RMENU:
			scanCode |= 0x80;
			break;
		default:
			break;
		}
		return scanCode;
	}

	void ShowHelp(const char* a_help)
	{
		if (ImGuiMCP::IsItemHovered()) {
			ImGuiMCP::SetTooltip("%s", a_help);
		}
	}

	template <std::size_t N>
	bool ComboSetting(const char* a_label, uint& a_value, const std::array<const char*, N>& a_items, const char* a_help)
	{
		int value = static_cast<int>(a_value);
		const bool changed = ImGuiMCP::Combo(a_label, &value, a_items.data(), static_cast<int>(a_items.size()));
		ShowHelp(a_help);
		if (changed) {
			a_value = static_cast<uint>(value);
		}
		return changed;
	}

	bool CheckboxSetting(const char* a_label, uint& a_value, const char* a_help)
	{
		bool value = a_value != 0;
		const bool changed = ImGuiMCP::Checkbox(a_label, &value);
		ShowHelp(a_help);
		if (changed) {
			a_value = value ? 1u : 0u;
		}
		return changed;
	}

	bool SliderIntSetting(const char* a_label, uint& a_value, int a_min, int a_max, const char* a_format, const char* a_help)
	{
		int value = static_cast<int>(a_value);
		const bool changed = ImGuiMCP::SliderInt(a_label, &value, a_min, a_max, a_format);
		ShowHelp(a_help);
		if (changed) {
			a_value = static_cast<uint>(value);
		}
		return changed;
	}

	bool SliderFloatSetting(const char* a_label, float& a_value, float a_min, float a_max, const char* a_format, const char* a_help)
	{
		const bool changed = ImGuiMCP::SliderFloat(a_label, &a_value, a_min, a_max, a_format);
		ShowHelp(a_help);
		return changed;
	}

	void BeginHotkeyCapture(bool& a_capturing, std::array<bool, 256>& a_previousState)
	{
		// Snapshot every VK when capture begins. The Bind click, held modifiers,
		// and persistent IME states (for example VK_HANGUL on Korean layouts)
		// must be released before they can produce a new press edge.
		for (int virtualKey = 0; virtualKey < static_cast<int>(a_previousState.size()); ++virtualKey) {
			a_previousState[virtualKey] = (::GetAsyncKeyState(virtualKey) & 0x8000) != 0;
		}
		a_capturing = true;
	}

	void HotkeySetting(
		const char* a_label,
		const char* a_id,
		bool& a_capturing,
		std::array<bool, 256>& a_previousState,
		const char* a_help)
	{
		const auto binding = F4SEMenuFramework::Hotkeys::GetBinding(a_id);
		const auto keyName = GetHotkeyKeyName(binding);
		ImGuiMCP::Text("%s: %s", a_label, keyName.c_str());
		ImGuiMCP::SameLine();

		if (a_capturing) {
			ImGuiMCP::TextDisabled("Press a key... (Esc cancels)");

			// Accept only an up -> down edge observed after capture started. This
			// prevents the Bind click or an already-active IME VK from being bound.
			for (int virtualKey = VK_LBUTTON; virtualKey <= 0xFE; ++virtualKey) {
				const bool isDown = (::GetAsyncKeyState(virtualKey) & 0x8000) != 0;
				const bool pressed = isDown && !a_previousState[virtualKey];
				a_previousState[virtualKey] = isDown;
				if (!pressed) {
					continue;
				}

				if (virtualKey == VK_ESCAPE) {
					a_capturing = false;
					break;
				}

				// Prefer the left/right-specific modifier VKs so Right Ctrl/Alt and
				// Right Shift do not collapse to their left-hand DIK codes.
				if (virtualKey == VK_SHIFT || virtualKey == VK_CONTROL || virtualKey == VK_MENU) {
					continue;
				}

				const auto frameworkCode = VirtualKeyToFrameworkHotkeyCode(virtualKey);
				if (frameworkCode == 0) {
					continue;
				}

				F4SEMenuFramework::Hotkeys::SetBinding(a_id, frameworkCode);
				a_capturing = false;
				break;
			}
			return;
		}

		if (ImGuiMCP::Button("Bind##dlssNRHotkey")) {
			BeginHotkeyCapture(a_capturing, a_previousState);
		}
		ShowHelp(a_help);

		if (binding != 0) {
			ImGuiMCP::SameLine();
			if (ImGuiMCP::Button("Clear##dlssNRHotkey")) {
				F4SEMenuFramework::Hotkeys::SetBinding(a_id, 0);
			}
			ShowHelp("Unbind the DLSS Neural Rendering toggle hotkey.");
		}
	}

	void InitializeEditState()
	{
		std::scoped_lock lock(g_stateMutex);
		g_editSettings = Upscaling::GetSingleton()->settings;
		g_editInitialized = true;
		g_dirty = false;
	}

	void QueueSettingsReload(bool a_force)
	{
		if (const auto tasks = F4SE::GetTaskInterface()) {
			tasks->AddTask([a_force] {
				if (a_force) {
					Upscaling::GetSingleton()->LoadSettings();
				} else {
					Upscaling::GetSingleton()->ReloadSettingsIfChanged();
				}
			});
		} else if (a_force) {
			Upscaling::GetSingleton()->LoadSettings();
		} else {
			Upscaling::GetSingleton()->ReloadSettingsIfChanged();
		}
	}

	void ToggleDLSSNR()
	{
		auto* upscaling = Upscaling::GetSingleton();
		auto updatedSettings = upscaling->settings;
		if (!updatedSettings.dlssNREnabled && !upscaling->IsNRSupported()) return;
		updatedSettings.dlssNREnabled = updatedSettings.dlssNREnabled == 0 ? 1u : 0u;
		if (!upscaling->SaveSettings(updatedSettings)) {
			logger::error("[Menu] Could not save DLSS-NR hotkey state");
			return;
		}

		upscaling->LoadSettings();
		logger::info("[Menu] DLSS Neural Rendering {} by hotkey", updatedSettings.dlssNREnabled != 0 ? "enabled" : "disabled");
	}

	void __stdcall OnToggleDLSSNRHotkey()
	{
		if (const auto tasks = F4SE::GetTaskInterface()) {
			tasks->AddTask([] { ToggleDLSSNR(); });
		} else {
			ToggleDLSSNR();
		}
	}

	std::atomic<bool> g_frameworkMenuOpen{ false };

	void __stdcall OnMenuEvent(F4SEMenuFramework::Events::Type a_type)
	{
		if (a_type == F4SEMenuFramework::Events::kOpenMenu) {
#ifdef UPSCALING_NR_CAPTURE
			NRDiagnosticCapture::MenuChanged(true);
#endif
			g_frameworkMenuOpen.store(true, std::memory_order_relaxed);
			InitializeEditState();
			return;
		}

		if (a_type != F4SEMenuFramework::Events::kCloseMenu) {
			return;
		}
		g_frameworkMenuOpen.store(false, std::memory_order_relaxed);
#ifdef UPSCALING_NR_CAPTURE
		NRDiagnosticCapture::MenuChanged(false);
#endif
		g_dlssNRHotkeyCapturing = false;

		std::optional<Settings> settingsToSave;
		{
			std::scoped_lock lock(g_stateMutex);
			if (g_editInitialized && g_dirty) {
				settingsToSave = g_editSettings;
			}
			g_editInitialized = false;
			g_dirty = false;
		}

		if (settingsToSave) {
			if (!Upscaling::GetSingleton()->SaveSettings(*settingsToSave)) {
				logger::error("[Menu] Could not save Upscaling settings");
				return;
			}
			QueueSettingsReload(true);
		} else {
			// Also catches settings written by another UI while the framework was open.
			QueueSettingsReload(false);
		}
	}

	void __stdcall RenderSettings()
	{
		std::scoped_lock lock(g_stateMutex);
		if (!g_editInitialized) {
			g_editSettings = Upscaling::GetSingleton()->settings;
			g_editInitialized = true;
			g_dirty = false;
		}

		auto& settings = g_editSettings;
		bool changed = false;

		ImGuiMCP::TextWrapped("Changes are saved and applied when the F4SE Menu Framework closes.");
		const auto streamline = Streamline::GetSingleton();
		if (streamline->initialized) {
			ImGuiMCP::TextDisabled(
				"Runtime: DLSS %s | DLSS-NR %s | DLSS Frame Generation %s | Reflex %s",
				streamline->featureDLSS ? "available" : "unavailable",
				streamline->IsNRSupported(false) ? (streamline->featureDLSSNR ? "available" : "direct path") : "unavailable",
				Upscaling::GetSingleton()->dlssgAdapterSupported ? "available" : "unavailable",
				streamline->featureReflex ? "available" : "unavailable");
		}

		ImGuiMCP::SeparatorText("Upscaling");
		static constexpr std::array upscaleMethods{ "Disabled", "AMD FSR", "NVIDIA DLSS", "Intel XeSS" };
		changed |= ComboSetting(
			"Upscale Method",
			settings.upscaleMethodPreference,
			upscaleMethods,
			"Selects the preferred temporal upscaler. DLSS falls back to FSR when unavailable.");

		static constexpr std::array qualityModes{ "Native AA", "Quality", "Balanced", "Performance", "Ultra Performance" };
		changed |= ComboSetting(
			"Quality Mode",
			settings.qualityMode,
			qualityModes,
			"Controls the render resolution used by the temporal upscaler.");
		changed |= SliderFloatSetting(
			"Sharpness",
			settings.sharpness,
			0.0f,
			1.0f,
			"%.2f",
			"Controls NVIDIA Image Scaling sharpen for DLSS and RCAS for FSR. XeSS uses its built-in reconstruction without this sharpen pass.");

		const bool dlssSelected = settings.upscaleMethodPreference == static_cast<uint>(Upscaling::UpscaleMethod::kDLSS);
		if (dlssSelected) {
			static constexpr std::array dlssPresets{ "Recommended", "Default", "K", "M", "L" };
			changed |= ComboSetting(
				"DLSS Model Preset",
				settings.dlssModelPreset,
				dlssPresets,
				"Recommended uses K for DLAA/Quality/Balanced, M for Performance, and L for Ultra Performance.");
		}

		ImGuiMCP::SeparatorText("Frame Generation");
		static constexpr std::array fgProviders{ "DLSS-G", "FSR FG", "XeSS FG" };
		changed |= ComboSetting("FG Provider", settings.frameGenerationProvider, fgProviders,
			"Applied after pending generated frames have finished. DLSS-G falls back to XeSS FG when unsupported; FP16/scRGB output automatically uses FSR FG for this session.");
		ImGuiMCP::TextDisabled("Active FG provider: %s", Upscaling::GetSingleton()->GetFGProviderName());
		if (Upscaling::GetSingleton()->FGProviderChangePending())
			ImGuiMCP::TextWrapped("Switching FG provider...");
		if (Upscaling::GetSingleton()->GetFGProvider() == Upscaling::FGProvider::FSR &&
			settings.frameGenerationProvider != static_cast<uint>(Upscaling::FGProvider::FSR) &&
			DX12SwapChain::GetSingleton()->swapChainDesc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT)
			ImGuiMCP::TextWrapped("FP16/scRGB output uses FSR FG instead of DLSS-G or XeSS FG. DLSS SR remains available.");
		if (const auto* reason = XeSS::GetSingleton()->FailureReason()) ImGuiMCP::TextWrapped("%s", reason);
		const bool upscalingDisabled = settings.upscaleMethodPreference == static_cast<uint>(Upscaling::UpscaleMethod::kDisabled);
		const auto* upscaling = Upscaling::GetSingleton();
		const auto selectedProvider = settings.frameGenerationProvider == upscaling->appliedFGPreference ?
			upscaling->GetFGProvider() : upscaling->ResolveFGPreference(settings.frameGenerationProvider, DX12SwapChain::GetSingleton()->swapChainDesc.Format);
		ImGuiMCP::BeginDisabled(selectedProvider == Upscaling::FGProvider::Unavailable);
		static constexpr std::array frameGenerationModes{ "Disabled", "On", "Auto (menu handling)" };
		changed |= ComboSetting(
			"Frame Generation",
			settings.frameGenerationMode,
			frameGenerationModes,
			"Enables the active FG provider at native resolution or with any SR method.");
		ImGuiMCP::EndDisabled();

		const bool frameGenerationDisabled = settings.frameGenerationMode == 0 || selectedProvider == Upscaling::FGProvider::Unavailable;
		// The provider and its multiplier are committed together when the menu closes.
		static constexpr std::array generatedFrameCounts{ "1 (2x)", "2 (3x)", "3 (4x)", "4 (5x)", "5 (6x)" };
		static constexpr std::array xeCounts{ "1 (2x)", "2 (3x)", "3 (4x)", "4 (5x)", "5 (6x)", "6 (7x)", "7 (8x)" };
		ImGuiMCP::BeginDisabled(frameGenerationDisabled);
		if (selectedProvider == Upscaling::FGProvider::DLSSG) {
			changed |= ComboSetting("Generated Frames", settings.dlssgGeneratedFrames, generatedFrameCounts,
				"Saved for the active DLSS-G provider. The runtime clamps unsupported values.");
		} else if (selectedProvider == Upscaling::FGProvider::XeSS) {
			changed |= ComboSetting("Generated Frames", settings.xessGeneratedFrames, xeCounts,
				"Saved for the active XeSS FG provider and clamped to runtime support.");
			ImGuiMCP::TextDisabled("XeSS runtime maximum: %ux | Low latency: XeLL", XeSS::GetSingleton()->MaxGeneratedFrames() + 1);
		} else if (selectedProvider == Upscaling::FGProvider::FSR) {
			ImGuiMCP::TextDisabled("Generated Frames: 1 (2x, fixed)");
		} else {
			ImGuiMCP::TextDisabled("Generated Frames: unavailable");
		}
		ImGuiMCP::EndDisabled();

		if (selectedProvider == Upscaling::FGProvider::DLSSG) {
			ImGuiMCP::BeginDisabled(frameGenerationDisabled || !upscaling->dlssgAdapterSupported);
			changed |= CheckboxSetting("Dynamic Multi Frame Generation", settings.dynamicMFGEnabled,
				"Lets Streamline dynamically select the generated-frame multiplier when supported.");
			ImGuiMCP::BeginDisabled(settings.dynamicMFGEnabled == 0);
			changed |= SliderIntSetting("Dynamic Target FPS", settings.dynamicMFGTargetFPS, 0, 500, "%d FPS",
				"Target output frame rate. Zero lets Streamline use the display refresh rate.");
			ImGuiMCP::EndDisabled();
			ImGuiMCP::EndDisabled();
		}
		static constexpr std::array reflexModes{ "Off", "On", "On + Boost", "Reflex 2 (Frame Warp)", "Reflex 2 (Frame Warp) + Boost" };
		changed |= ComboSetting(
			"NVIDIA Reflex",
			settings.reflexMode,
			reflexModes,
			"Reflex 2 adds late mouse rotation to the rendered world before HUD composition. Experimental with frame generation.");
		if (!frameGenerationDisabled && selectedProvider == Upscaling::FGProvider::XeSS)
			ImGuiMCP::TextDisabled("XeSS FG uses XeLL for latency control. Frame Warp is independent.");
		if (FrameWarp::Selected(settings.reflexMode)) {
			if (!streamline->frameWarpRuntime)
				ImGuiMCP::TextWrapped("Frame Warp needs nvngx_latewarp.dll in Data/F4SE/Plugins/Upscaling/Streamline. Low latency is unchanged.");
			else if (!DX12SwapChain::GetSingleton()->FrameWarpAvailable())
				ImGuiMCP::TextWrapped("Frame Warp is unavailable. See Upscaling.log for details.");
			else
				ImGuiMCP::TextDisabled("Mouse look only. Move the camera to calibrate after loading.");
		}

		ImGuiMCP::SeparatorText("FPS Limiter");
		static constexpr std::array vsyncModes{ "Game setting", "Off", "On" };
		changed |= ComboSetting("VSync", settings.vsyncMode, vsyncModes,
			"D3D12 output VSync, including FG. On disables DLSS-G if its runtime does not support VSync. Driver overrides still apply.");
		changed |= SliderIntSetting("Output FPS Limit", settings.outputFPSLimit, 0, 500, "%d FPS",
			"Reflex-independent frame-start pacing for D3D12 output. 0 disables; values below 10 become 10. Includes FG. Dynamic MFG uses its maximum multiplier conservatively and may run below the target. A cap alone does not prevent tearing; use VSync/VRR.");

		ImGuiMCP::SeparatorText("DLSS NR");
		const bool nrSupported = streamline->IsNRSupported(false);
		if (!nrSupported)
			ImGuiMCP::TextWrapped("NR is unavailable for this GPU/driver/runtime at the selected stage.");
		ImGuiMCP::BeginDisabled(upscalingDisabled || !nrSupported);

		changed |= CheckboxSetting(
			"DLSS Neural Rendering",
			settings.dlssNREnabled,
			"Runs experimental DLSS-NR at the selected stage. NR failure preserves the SR path.");
		ImGuiMCP::BeginDisabled(settings.dlssNREnabled == 0);
		changed |= CheckboxSetting("Disable NR in menus", settings.dlssNRDisableInMenus,
			"Skip Neural Rendering while the game is paused in a menu or loading.");
		static constexpr std::array nrPositions{ "Before SR", "After SR" };
		changed |= ComboSetting("NR Position", settings.dlssNRPosition, nrPositions,
			"Before SR processes render resolution. After SR processes display resolution before UI composition and costs more GPU time and memory.");
		if (settings.dlssNRPosition == 1 && !streamline->IsNRSupported(true))
			ImGuiMCP::TextWrapped("After SR requires Direct NR support; NR is skipped at this stage. Select Before SR.");
		changed |= SliderIntSetting(
			"NR Passes",
			settings.dlssNRPassCount,
			1,
			3,
			"%d",
			"Runs up to three independent direct-NGX NR histories. Streamline-native NR remains single-pass.");
		static constexpr std::array nrStyles{ "Default", "Natural", "Cinematic" };
		static constexpr std::array nrPresets{ "Default", "Preset 1 (preview)", "Preset 2 (preview)", "Preset 3 (preview)" };
		const bool nativeSinglePass = settings.dlssNRPosition == 0 && streamline->featureDLSSNR && streamline->slDLSSNRSetOptions;
		if (settings.dlssNRPassCount >= 2) {
			ImGuiMCP::BeginDisabled(nativeSinglePass);
			changed |= CheckboxSetting("Separate setting per pass", settings.dlssNRSeparatePassSettings,
				"Give passes 2 and 3 their own preset, style, mask and strengths. Off preserves shared settings and disables repeated local tone enhancement.");
			ImGuiMCP::EndDisabled();
			if (nativeSinglePass) ImGuiMCP::TextWrapped("Streamline-native NR only runs one pass; separate settings require Direct NR.");
		}
		const bool separatePasses = settings.dlssNRPassCount >= 2 && settings.dlssNRSeparatePassSettings != 0;
		if (separatePasses) ImGuiMCP::SeparatorText("NR Pass 1");
		changed |= ComboSetting("NR Preset", settings.dlssNRPreset, nrPresets, "NR network preset. Changing it recreates the affected NR feature.");
		changed |= ComboSetting(
			"NR Style",
			settings.dlssNRStyle,
			nrStyles,
			"Selects the Neural Rendering appearance style.");
		changed |= SliderFloatSetting("NR Intensity", settings.dlssNRIntensity, 0.0f, 1.0f, "%.2f", "Controls overall Neural Rendering strength.");
		changed |= SliderFloatSetting("Local Tone Strength", settings.dlssNRLocalToneStrength, 0.0f, 2.0f, "%.2f", "Controls local tone enhancement. Values above 1 are experimental.");
		changed |= SliderFloatSetting("Local Structure Strength", settings.dlssNRLocalStructureStrength, 0.0f, 2.0f, "%.2f", "Controls local structure enhancement. Values above 1 are experimental.");
		changed |= CheckboxSetting(
			"Automatic Mask",
			settings.dlssNRUseAutoMask,
			"Lets DLSS-NR infer its own screen-space control mask when no application mask is supplied.");
		ImGuiMCP::BeginDisabled(settings.dlssNRUseAutoMask == 0);
		changed |= SliderFloatSetting(
			"Skin Structure Strength",
			settings.dlssNRSkinStructureStrength,
			-1.0f,
			2.0f,
			"%.2f",
			"Controls structure enhancement in inferred skin regions. -1 inherits Local Structure Strength. Values above 1 are experimental.");
		ImGuiMCP::EndDisabled();
		if (separatePasses) {
			ImGuiMCP::BeginDisabled(nativeSinglePass);
			for (uint i = 0; i + 1 < std::clamp(settings.dlssNRPassCount, 1u, 3u); ++i) {
				auto& pass = settings.dlssNRPassOptions[i];
				const auto number = i + 2;
				ImGuiMCP::SeparatorText(std::format("NR Pass {}", number).c_str());
				changed |= ComboSetting(std::format("Preset##NR{}", number).c_str(), pass.preset, nrPresets, "Recreates only this pass when changed.");
				changed |= ComboSetting(std::format("Style##NR{}", number).c_str(), pass.style, nrStyles, "Appearance style for this pass.");
				changed |= SliderFloatSetting(std::format("Intensity##NR{}", number).c_str(), pass.intensity, 0.0f, 1.0f, "%.2f", "Overall strength for this pass.");
				changed |= SliderFloatSetting(std::format("Local Tone Strength##NR{}", number).c_str(), pass.localToneStrength, 0.0f, 2.0f, "%.2f", "0 preserves the previous pass's tone mapping. Nonzero applies additional tone enhancement.");
				changed |= SliderFloatSetting(std::format("Local Structure Strength##NR{}", number).c_str(), pass.localStructureStrength, 0.0f, 2.0f, "%.2f", "Structure strength for this pass.");
				uint mask = pass.useAutoMask ? 1u : 0u;
				if (CheckboxSetting(std::format("Automatic Mask##NR{}", number).c_str(), mask, "Infer a mask for this pass.")) {
					pass.useAutoMask = mask != 0;
					changed = true;
				}
				ImGuiMCP::BeginDisabled(!pass.useAutoMask);
				changed |= SliderFloatSetting(std::format("Skin Structure Strength##NR{}", number).c_str(), pass.skinStructureStrength, -1.0f, 2.0f, "%.2f", "-1 inherits this pass's Local Structure Strength.");
				ImGuiMCP::EndDisabled();
			}
			ImGuiMCP::EndDisabled();
		}
		ImGuiMCP::EndDisabled();
		ImGuiMCP::EndDisabled();

#ifdef UPSCALING_NR_CAPTURE
		ImGuiMCP::SeparatorText("NR Diagnostic Capture");
		if (ImGuiMCP::Button("Arm 32-frame NR capture")) {
			NRDiagnosticCapture::Arm();
		}
		ShowHelp("Close this menu to start a 2-second countdown. Requires active DLSS NR. Saves raw input, motion, depth, NR and SR output plus JSON metadata. GPU copies can affect performance during capture.");
		ImGuiMCP::Text("%s", NRDiagnosticCapture::Status().c_str());
#endif

		ImGuiMCP::BeginDisabled(g_dlssNRHotkeyHandle < 0);
		HotkeySetting(
			"DLSS NR Toggle Hotkey",
			kDLSSNRHotkeyID,
			g_dlssNRHotkeyCapturing,
			g_dlssNRHotkeyPreviousState,
			"Press Bind, then press a keyboard key or mouse button. Conflicts are confirmed by F4SE Menu Framework.");
		ImGuiMCP::EndDisabled();
		if (g_dlssNRHotkeyHandle < 0) {
			ImGuiMCP::TextDisabled("Hotkey binding requires a F4SE Menu Framework version with the plugin hotkey API.");
		}

		ImGuiMCP::SeparatorText("OSD");
		static constexpr std::array osdModes{ "Disabled", "Compact", "Detailed" };
		changed |= ComboSetting(
			"On-Screen Display",
			settings.osdMode,
			osdModes,
			"Shows FPS, rendering status and GPU memory for the active presenter.");

		ImGuiMCP::SeparatorText("Misc");
		changed |= SliderIntSetting(
			"Extra VRAM Budget",
			settings.extraVRAMBudgetMB,
			0,
			2048,
			"%d MiB",
			"Reserves additional VRAM by reducing the engine's mipmap upgrade budget. The automatic reserve is unchanged; at least half of the original engine budget is always retained.");

		g_dirty |= changed;
	}
}

bool UpscalingMenu::IsOpen()
{
	return g_frameworkMenuOpen.load(std::memory_order_relaxed);
}

void UpscalingMenu::Register()
{
	if (g_registered) {
		return;
	}

	if (!F4SEMenuFramework::IsInstalled()) {
		logger::warn("[Menu] F4SE Menu Framework is not installed; native settings page is unavailable");
		return;
	}

	F4SEMenuFramework::SetSection("Upscaling");
	if (!F4SEMenuFramework::AddSectionItem("Settings", RenderSettings)) {
		logger::error("[Menu] F4SE Menu Framework did not expose AddSectionItem");
		return;
	}

	g_menuEventHandle = F4SEMenuFramework::Events::Register(OnMenuEvent);
	if (g_menuEventHandle < 0) {
		logger::error("[Menu] F4SE Menu Framework did not expose menu lifecycle events");
		return;
	}

	// Scan code 0 intentionally leaves the action unbound until the player uses
	// the binding button in Upscaling's DLSS NR section.
	g_dlssNRHotkeyHandle = F4SEMenuFramework::Hotkeys::Register(kDLSSNRHotkeyID, 0, OnToggleDLSSNRHotkey);
	if (g_dlssNRHotkeyHandle < 0) {
		logger::warn("[Menu] F4SE Menu Framework did not expose the plugin hotkey API; DLSS-NR hotkey is unavailable");
	}

	g_registered = true;
	logger::info(
		"[Menu] Registered Upscaling settings{} with F4SE Menu Framework",
		g_dlssNRHotkeyHandle >= 0 ? " and DLSS-NR hotkey" : "");
}
