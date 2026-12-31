#include "XeSS.h"
#include "Upscaling.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <d3dcompiler.h>
#include <filesystem>
#include <intrin.h>
#include <limits>
#include <mutex>
#include <memory>
#include <Psapi.h>
#include <SimpleIni.h>
#include <utility>
#include <vector>

#include "DX12SwapChain.h"
#include "FrameTiming.h"
#include "ENBRenderDomain.h"
#include "NativeInterfaceUI.h"
#include "Screenshot.h"
#include "ReShadeDepth.h"
#include "PipboyTemporalMask.h"
#include <Scaleform/G/GFx_Viewport.h>
#include "TextureMemoryReserve.h"
#include "FeatureRetryPolicy.h"
#include "UpscalingMenu.h"

extern bool enbLoaded;

static RE::BSGraphics::Renderer* g_nativeUIRenderer = nullptr;
static thread_local bool g_nativeScreenSpaceUI = false;
static uint32_t g_upscalingUpdateFrame = UINT32_MAX;

namespace
{
	bool EngineOwnsFrozenBackground()
	{
		// Main::DrawWorld_And_UI saves and disables TAA before capturing RT1
		// into RT15. This stays set while Render_PreUI is skipped, including
		// engine-forced freezes that have no menu on the stack.
		static REL::Relocation<const bool*> taaSaved{ REL::ID{ 1256383, 2698092 } };
		const auto* ui = RE::UI::GetSingleton();
		return *taaSaved || (ui && ui->freezeFramePause != 0);
	}

	inline constexpr char kPreUIMarker[] = "World.PreUI";
	inline constexpr char kPrePassZMarker[] = "World.DeferredPrePass.ZPrePass";
	inline constexpr char kPrePassFirstPersonMarker[] = "World.DeferredPrePass.FirstPersonBatches";
	inline constexpr char kPrePassWorldBatchesMarker[] = "World.DeferredPrePass.WorldBatches";
	inline constexpr char kPrePassGeometry0Marker[] = "World.DeferredPrePass.GeometryGroup0";
	inline constexpr char kPrePassDistantObjectsMarker[] = "World.DeferredPrePass.DistantObjects";
	inline constexpr char kPrePassGeometry1Marker[] = "World.DeferredPrePass.GeometryGroup1";
	inline constexpr char kDeferredLightsMarker[] = "World.DeferredLights";
	inline constexpr char kDeferredLightsPassMarker[] = "World.DeferredLights.Fullscreen";
	inline constexpr char kDeferredCompositeMarker[] = "World.DeferredComposite";
	inline constexpr char kDeferredMainCompositeMarker[] = "World.DeferredComposite.Main";
	inline constexpr char kPostUIMarker[] = "World.PostUI";

	template <const char* Marker, class Result = void, class... Args>
	struct ProfileRenderCall
	{
		static Result thunk(Args... args)
		{
			FrameTiming::CpuScope cpu(Marker);
			FrameTiming::Gpu11Scope gpu(Marker);
			return func(args...);
		}

		static void Install(std::uintptr_t call, REL::ID expected)
		{
			if (stl::is_readable_memory(call, 5)) {
				const auto* instruction = reinterpret_cast<const std::uint8_t*>(call);
				std::int32_t displacement = 0;
				std::memcpy(&displacement, instruction + 1, sizeof(displacement));
				const auto target = static_cast<std::uintptr_t>(static_cast<std::intptr_t>(call + 5) + displacement);
				if (instruction[0] == 0xE8 && target == expected.address()) {
					stl::write_thunk_call<ProfileRenderCall>(call);
					return;
				}
			}
			logger::warn("[Frame timing] {} call site did not match", Marker);
		}

		static inline REL::Relocation<decltype(thunk)> func;
	};
}

struct Main_Run_OnIdle
{
	static void thunk(RE::Main* a_main)
	{
		Upscaling::GetSingleton()->PollSettingsHotReload();
		const auto nextFrame = Util::State_GetSingleton()->frameCount + 1;
		DX12SwapChain::GetSingleton()->WaitForFrameStart();
		Streamline::GetSingleton()->BeginSimulationFrame(nextFrame);
		func(a_main);
		// Alt-Tab can skip Renderer::Begin. A serving-thread loading draw may
		// already have closed this frame; the close operation is idempotent.
		Streamline::GetSingleton()->EndSimulationFrame(nextFrame);
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

// Input sampled at the end of a loading iteration belongs to the next
// iteration. Open its real simulation scope before polling; Renderer::Begin
// closes it, or Main::OnIdle adopts the same frame if loading stops.
struct Loading_PollInputDevices
{
	static void thunk(void* a_manager, float a_delta)
	{
		DX12SwapChain::GetSingleton()->WaitForFrameStart();
		Streamline::GetSingleton()->BeginSimulationFrame(Util::State_GetSingleton()->frameCount + 1);
		func(a_manager, a_delta);
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

struct Scaleform_SetNativeScreenTarget
{
	static void thunk(void* a_renderer)
	{
		if (g_nativeScreenSpaceUI && g_nativeUIRenderer) {
			auto* manager = Util::RenderTargetManager_GetSingleton();
			using SetTarget = void (*)(RE::BSGraphics::RenderTargetManager*, int, int, RE::BSGraphics::SetRenderTargetMode);
			static REL::Relocation<SetTarget> setTarget{ REL::ID{ 1502425, 2277188 } };
			using Viewport = void (*)(RE::BSGraphics::RenderTargetManager*);
			static REL::Relocation<Viewport> forceViewport{ REL::ID{ 1208720, 2277193 } };
			using Flush = void (*)(RE::BSGraphics::Renderer*);
			static REL::Relocation<Flush> flush{ REL::ID{ 952687, 2276835 } };
			setTarget(manager, 0, 0, RE::BSGraphics::SetRenderTargetMode::kNoClear);
			forceViewport(manager);
			flush(g_nativeUIRenderer);
		}
		if (g_nativeScreenSpaceUI || NativeInterfaceUI::IsRendering()) {
			// Scaleform caches a surface per platform render-target ID. RT0 was
			// cached while it still referred to the scene-sized proxy, so rebuild
			// that cache only when the native UI allocation changes.
			static uint64_t cachedGeneration = 0;
			const auto generation = DX12SwapChain::GetSingleton()->NativeUIGeneration();
			if (cachedGeneration != generation) {
				using ClearTargets = void (*)(void*);
				static REL::Relocation<ClearTargets> clearTargets{ REL::ID{ 989116, 2284945 } };
				clearTargets(a_renderer);
				cachedGeneration = generation;
				logger::info("[ENB UI] Rebuilt Scaleform render-target cache for native generation {}", generation);
			}
		}
		func(a_renderer);
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

struct Renderer_Begin_ENBDomains
{
	static void thunk(RE::BSGraphics::Renderer* a_renderer, uint32_t a_window)
	{
		const auto renderFrame = a_window == 0 ? Util::State_GetSingleton()->frameCount + 1 : UINT32_MAX;
		FrameTiming::CpuScope timing("Renderer.Begin", renderFrame);
		auto* swap = DX12SwapChain::GetSingleton();
		g_nativeUIRenderer = a_renderer;
		swap->EndNativeUI();
		if (a_window == 0) {
			FrameTiming::Begin11(reinterpret_cast<ID3D11DeviceContext*>(RE::BSGraphics::GetRendererData()->context), renderFrame);
			swap->BeginLoadingFrame();
			Streamline::GetSingleton()->EndSimulationFrame(renderFrame);
			swap->UpdatePresentationBackend();
			// OG and AE increment State::frameCount inside Begin. Acquire that
			// upcoming token before rendering; late constants reuse it without Sleep.
			Streamline::GetSingleton()->BeginRenderFrame(renderFrame);
		}
		if (a_window == 0 && ENBRenderDomain::Get().Active() && swap->IsReady() && !swap->IsWindowUnavailable()) {
			auto& domain = ENBRenderDomain::Get();
			const auto& settings = Upscaling::GetSingleton()->settings;
			const auto requested = settings.upscaleMethodPreference == 0 ? 0u : std::min(settings.qualityMode, 4u);
			domain.qualityChangePending = requested != domain.Quality();
			if (Util::CaptureInitialRenderTargetBindings() && domain.qualityChangePending &&
				!RE::BSGraphics::GetRendererData()->requestWindowSizeChange) {
				auto* sl = Streamline::GetSingleton();
				if (sl->dlssgActive) {
					sl->RequestDLSSGDisable();
				} else if (!sl->NeedsDLSSGPresentSafety() && !FidelityFX::GetSingleton()->IsFrameGenerationEnabled()) {
					static uint32_t nextAttempt = 0;
					const auto frame = Util::State_GetSingleton()->frameCount;
					if (frame >= nextAttempt) {
						const auto result = swap->ResizeENBScene(requested);
						if (SUCCEEDED(result)) {
							domain.qualityChangePending = false;
							nextAttempt = 0;
						} else {
							nextAttempt = frame + 120;
							logger::error("[ENB scene resize] Quality {} not applied hr=0x{:08X}; retaining active quality {}", requested,
								static_cast<uint32_t>(result), domain.Quality());
						}
					}
				}
			}
		}
		func(a_renderer, a_window);
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

struct UI_ScreenSpace_RenderMenus_Native
{
	static void thunk(void* a_ui)
	{
		FrameTiming::CpuScope cpu("UI.ScreenSpace");
		FrameTiming::Gpu11Scope gpu("UI.ScreenSpace");
		struct RestoreScreenSpaceFlag
		{
			bool previous = g_nativeScreenSpaceUI;
			~RestoreScreenSpaceFlag() { g_nativeScreenSpaceUI = previous; }
		} restore;
		auto& domain = ENBRenderDomain::Get();
		auto* swap = DX12SwapChain::GetSingleton();
		g_nativeScreenSpaceUI = domain.Active() && swap->BeginNativeUI();
		// LevelUpMenu's Scaleform art has persistent partial alpha and multiply
		// blends. Give it the actual scene destination, as the native D3D11
		// swapchain would, instead of rendering it onto transparent black.
		static const RE::BSFixedString levelUpMenuName{ "LevelUpMenu" };
		if (const auto* ui = RE::UI::GetSingleton(); ui && ui->GetMenuOpen(levelUpMenuName)) {
			swap->PrepareNativeUIForEngineComposition("UI.ResolveForLevelUp");
		}
		func(a_ui);
		swap->PublishNativeUIForOverlays();
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

/** @brief Keep Begin's framebuffer metadata in the actual D3D11 allocation domain. */
struct Renderer_Begin_SetFrameBufferProperties
{
	static void thunk(RE::BSGraphics::RenderTargetManager* a_manager,
		const RE::BSGraphics::RenderTargetProperties& a_properties)
	{
		const auto& domain = ENBRenderDomain::Get();
		if (domain.Active()) {
			// Begin has already selected this window's RT0 views, but constructs
			// these properties from GetClientRect (D), not GetBuffer (R).
			// Inspect RT0 rather than changing the HWND or all logical RT sizes.
			const auto* renderer = RE::BSGraphics::GetRendererData();
			if (renderer && renderer->renderTargets[0].srView) {
				winrt::com_ptr<ID3D11Resource> resource;
				reinterpret_cast<ID3D11ShaderResourceView*>(renderer->renderTargets[0].srView)->GetResource(resource.put());
				const auto texture = resource.try_as<ID3D11Texture2D>();
				if (texture) {
					D3D11_TEXTURE2D_DESC desc{};
					texture->GetDesc(&desc);
					// Leave other renderer windows on their original path.
					if (desc.Width == domain.Width() && desc.Height == domain.Height()) {
						auto properties = a_properties;
						properties.width = desc.Width;
						properties.height = desc.Height;
						func(a_manager, properties);
						static bool logged = false;
						if (!logged) {
							logger::info("[ENB domain] Renderer::Begin framebuffer metadata {}x{} -> {}x{} (actual RT0); HWND/display unchanged",
								a_properties.width, a_properties.height, properties.width, properties.height);
							logged = true;
						}
						return;
					}
				}
			}
		}
		func(a_manager, a_properties);
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

/** @brief Hook for updating jitter, dynamic resolution, and resources */
struct BSGraphics_State_UpdateDynamicResolution
{
	static void thunk(RE::BSGraphics::RenderTargetManager* This,
		RE::NiPoint3* a2,
		RE::NiPoint3* a3,
		RE::NiPoint3* a4,
		RE::NiPoint3* a5)
	{
		ENBRenderDomain::Get().ApplySceneDimensions();
		func(This, a2, a3, a4, a5);
		Upscaling::GetSingleton()->UpdateUpscaling();
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

/** @brief Hook to disable TAA when alternative scaling method is active */
struct ImageSpaceEffectTemporalAA_IsActive
{
	static bool thunk(struct ImageSpaceEffectTemporalAA* This)
	{
		if (EngineOwnsFrozenBackground()) {
			return false;
		}
		const auto method = Upscaling::GetSingleton()->upscaleMethod;
		return (method == Upscaling::UpscaleMethod::kDisabled ||
			(ENBRenderDomain::Get().Active() && method == Upscaling::UpscaleMethod::kSpatialFallback)) && func(This);
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

struct ImageSpaceEffectTemporalAA_Render
{
	static void thunk(struct ImageSpaceEffectTemporalAA* effect, RE::BSTriShape* geometry, RE::ImageSpaceEffectParam* params)
	{
		FrameTiming::CpuScope cpu("World.GameTAA");
		FrameTiming::Gpu11Scope gpu("World.GameTAA");
		func(effect, geometry, params);
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

/** @brief Keep workbench item 3D in the post-upscale Interface3D/UI phase */
struct Interface3D_Renderer_Create
{
	static RE::Interface3D::Renderer* thunk(
		const RE::BSFixedString& a_name,
		RE::UI_DEPTH_PRIORITY a_depth,
		float a_fov,
		bool a_alwaysRenderWhenEnabled)
	{
		auto renderer = func(a_name, a_depth, a_fov, a_alwaysRenderWhenEnabled);
		if (renderer &&
			Upscaling::GetSingleton()->upscaleMethod != Upscaling::UpscaleMethod::kDisabled &&
			(a_name == "WorkbenchItem3D" || a_name == "Container3D" || a_name == "PipboyMenu")) {
			renderer->postAA = true;
			renderer->useFullPremultAlpha = true;
			// Promoting the Pip-Boy into the post-AA pass also drops it into
			// PowerArmorRenderer's UI_DEPTH_PRIORITY::kStandard group, which vanilla
			// never shares with it (vanilla draws the Pip-Boy in the later
			// postAA=false pass). Interface3D::RenderAll re-sorts the renderer array
			// in place on every call with an unstable sort keyed only on
			// Renderer::depth, so renderers tied at kStandard get rotated and the
			// Pip-Boy and the power-armour HUD swap draw order between frames. That
			// order decides which side of the one-shot scene flatten the Pip-Boy
			// lands on, and HUDGlass blending reads its destination, so their
			// overlap alternates. kPipboy is unused by any renderer, so giving the
			// Pip-Boy its own key only pins the order - and pins it where vanilla
			// puts it: the Pip-Boy last, over a HUD glass that read the plain scene.
			if (a_name == "PipboyMenu" && a_depth == RE::UI_DEPTH_PRIORITY::kStandard) {
				renderer->depth = RE::UI_DEPTH_PRIORITY::kPipboy;
			}
		}
		return renderer;
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

/** @brief Size custom-rendered menu movies (Pip-Boy, terminals) from unscaled render targets */
struct Interface3D_Renderer_SetViewport
{
	static void thunk(RE::Interface3D::Renderer* a_renderer, Scaleform::GFx::Movie* a_movie, const float* a_rect)
	{
		func(a_renderer, a_movie, a_rect);

		// The engine sizes the movie once, when the menu opens, from the render target
		// table. Menus open on another thread, so this can run while OverrideRenderTargets
		// has the table scaled and leave the screen shrunk until the menu is closed.
		using InitialTarget = uint32_t (*)(RE::Interface3D::Renderer*);
		static REL::Relocation<InitialTarget> initialTarget{ REL::ID{ 1111397, 2222575 } };
		const auto [width, height] = Upscaling::GetSingleton()->GetUnscaledRenderTargetSize(initialTarget(a_renderer));
		if (!width || !height) {
			return;
		}

		Scaleform::GFx::Viewport viewport{};
		a_movie->GetViewport(&viewport);
		if (viewport.bufferWidth == static_cast<int32_t>(width) && viewport.bufferHeight == static_cast<int32_t>(height)) {
			return;
		}

		// Same arithmetic as the engine; a_rect is { left, right, top, bottom }.
		viewport.bufferWidth = static_cast<int32_t>(width);
		viewport.bufferHeight = static_cast<int32_t>(height);
		viewport.left = static_cast<int32_t>(a_rect[0] * width);
		viewport.top = static_cast<int32_t>(a_rect[2] * height);
		viewport.width = static_cast<int32_t>((a_rect[1] - a_rect[0]) * width);
		viewport.height = static_cast<int32_t>((a_rect[3] - a_rect[2]) * height);
		a_movie->SetViewport(viewport);
		logger::info("[Interface3D] Corrected a menu viewport sized while render targets were scaled ({}x{})", width, height);
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

float originalDynamicHeightRatio = 1.0f;
float originalDynamicWidthRatio = 1.0f;

namespace
{
	constexpr const char* kSettingsPath = "Data\\MCM\\Settings\\Upscaling.ini";
	constexpr uint32_t kDLSSGResumeStableFrames = 2;
	constexpr uint64_t kFeatureRetryGameFrames = 5;
	constexpr uint32_t kFeatureFailuresBeforeRetryBlock = 3;
	FILETIME g_lastSettingsWriteTime{};
	bool g_hasLastSettingsWriteTime = false;
	bool g_lastSettingsFileExists = false;
	std::mutex g_settingsLoadMutex;
	std::atomic<bool> g_settingsHotReload{ false };
	bool g_textureMemoryReserveApplied = false;
	bool g_textureMemoryReserveEnabled = false;
	uint64_t g_textureMemoryOriginalLimit = 0;
	uint64_t g_textureMemoryRequestedReserve = 0;
	std::mutex g_textureMemoryReserveMutex;
	constexpr std::size_t kHFPFAELoadingLoopTrampolineSize = 64;
	REL::Trampoline g_hfpfAELoadingLoopTrampoline{ "HFPF AE Loading Loop"sv };
	constexpr std::ptrdiff_t kDynamicWidthRatioOffsetOG = 0xF88;
	constexpr std::ptrdiff_t kDynamicWidthRatioOffsetAE = 0xFB8;
	constexpr std::ptrdiff_t kDynamicHeightRatioOffsetOG = 0xF8C;
	constexpr std::ptrdiff_t kDynamicHeightRatioOffsetAE = 0xFBC;
	constexpr std::ptrdiff_t kDynamicResolutionActiveOffsetOG = 0xFA8;
	constexpr std::ptrdiff_t kDynamicResolutionActiveOffsetAE = 0xFE5;
	constexpr std::ptrdiff_t kServingThreadStateOffset = 0x68;
	constexpr std::ptrdiff_t kHFPFDisableLoadingAnimationPatchOffsetOG = 0x19D;
	constexpr std::ptrdiff_t kHFPFDisableLoadingAnimationPatchOffsetAE = 0x223;
	constexpr std::array<std::uint8_t, 4> kHFPFDisableLoadingAnimationPatchOG{ 0x0F, 0x1F, 0x40, 0x00 };
	constexpr std::array<std::uint8_t, 5> kHFPFDisableLoadingAnimationPatchAE{ 0x0F, 0x1F, 0x44, 0x00, 0x00 };
	constexpr std::array<std::uint8_t, 6> kHFPFAELoadingLoopBranch{ 0x0F, 0x84, 0xA7, 0xFE, 0xFF, 0xFF };
	// LockpickingMenu and BookMenu own a custom final composition over a frozen
	// background. Require both flags so unrelated custom-rendering menus (for
	// example PipboyMenu) keep their normal path. This also covers compatible
	// third-party menus.
	bool IsCustomRenderingMenuOpen()
	{
		const auto* ui = RE::UI::GetSingleton();
		if (!ui) {
			return false;
		}

		for (const auto& menu : ui->menuStack) {
			const auto* menuInstance = menu.get();
			if (!menuInstance || !menuInstance->OnStack()) {
				continue;
			}

			if (menuInstance->menuFlags.all(RE::UI_MENU_FLAGS::kCustomRendering) &&
				menuInstance->menuFlags.all(RE::UI_MENU_FLAGS::kFreezeFrameBackground)) {
				return true;
			}
		}

		return false;
	}

	struct JobListManager_ServingThread_DisplayLoadingScreen
	{
		static void thunk(void* a_this)
		{
			func(a_this);
			if (!DX12SwapChain::GetSingleton()->IsReady()) {
				return;
			}

			auto* state = reinterpret_cast<volatile std::int32_t*>(
				reinterpret_cast<std::byte*>(a_this) + kServingThreadStateOffset);
			while (*state == 2) {
				Sleep(250);
				if (*state != 2) {
					break;
				}
				try {
					func(a_this);
				} catch (const std::exception& e) {
					logger::error("[Upscaling] Loading-screen renderer repump aborted: {}", e.what());
					break;
				} catch (...) {
					logger::error("[Upscaling] Loading-screen renderer repump aborted by an unknown exception");
					break;
				}
			}
		}

		static inline REL::Relocation<decltype(thunk)> func;
	};

	template <std::size_t N>
	bool HasHFPFDisableLoadingAnimationPatch(
		std::uintptr_t a_servingThreadFunction,
		std::ptrdiff_t a_patchOffset,
		const std::array<std::uint8_t, N>& a_patch)
	{
		std::array<std::uint8_t, N> bytes{};
		std::memcpy(
			bytes.data(),
			reinterpret_cast<const void*>(a_servingThreadFunction + a_patchOffset),
			bytes.size());
		return bytes == a_patch;
	}

	std::uint32_t HFPFAELoadingLoopShouldExit(void* a_this) noexcept
	{
		if (!DX12SwapChain::GetSingleton()->IsReady()) {
			return 1;
		}

		const auto* state = reinterpret_cast<volatile const std::int32_t*>(
			reinterpret_cast<const std::byte*>(a_this) + kServingThreadStateOffset);
		if (*state != 2) {
			return 1;
		}

		Sleep(250);
		return *state == 2 ? 0u : 1u;
	}

	bool InstallHFPFAELoadingLoopCompatibility(std::uintptr_t a_servingThreadFunction)
	{
		const auto patchAddress =
			a_servingThreadFunction + kHFPFDisableLoadingAnimationPatchOffsetAE;
		if (!HasHFPFDisableLoadingAnimationPatch(
				a_servingThreadFunction,
				kHFPFDisableLoadingAnimationPatchOffsetAE,
				kHFPFDisableLoadingAnimationPatchAE) ||
			!std::equal(
				kHFPFAELoadingLoopBranch.begin(),
				kHFPFAELoadingLoopBranch.end(),
				reinterpret_cast<const std::uint8_t*>(patchAddress +
					kHFPFDisableLoadingAnimationPatchAE.size()))) {
			return false;
		}

		// AE inlines DisplayLoadingScreen into ServingThread::ThreadProc. Replace
		// only HFPF's five-byte NOP at the loop tail; detouring ID 2227631 as the
		// OG one-argument render helper would replace the entire thread procedure.
		if (g_hfpfAELoadingLoopTrampoline.empty()) {
			g_hfpfAELoadingLoopTrampoline.create(
				kHFPFAELoadingLoopTrampolineSize,
				reinterpret_cast<void*>(patchAddress));
		}

		constexpr std::size_t kStubSize = 26;
		auto* stub = static_cast<std::uint8_t*>(
			g_hfpfAELoadingLoopTrampoline.allocate(kStubSize));
		if (!stub) {
			return false;
		}
		const std::array<std::uint8_t, kStubSize> stubTemplate{
			0x48, 0x83, 0xEC, 0x28,                         // sub rsp,28h
			0x4C, 0x89, 0xF1,                               // mov rcx,r14
			0x48, 0xB8,                                     // mov rax,imm64
			0, 0, 0, 0, 0, 0, 0, 0,
			0xFF, 0xD0,                                     // call rax
			0x48, 0x83, 0xC4, 0x28,                         // add rsp,28h
			0x85, 0xC0,                                     // test eax,eax
			0xC3                                            // ret
		};
		std::memcpy(stub, stubTemplate.data(), stubTemplate.size());
		const auto helper = reinterpret_cast<std::uintptr_t>(&HFPFAELoadingLoopShouldExit);
		std::memcpy(stub + 9, &helper, sizeof(helper));

		const auto displacement64 = reinterpret_cast<std::int64_t>(stub) -
			static_cast<std::int64_t>(patchAddress + 5);
		if (displacement64 < std::numeric_limits<std::int32_t>::min() ||
			displacement64 > std::numeric_limits<std::int32_t>::max()) {
			return false;
		}

		std::array<std::uint8_t, 5> callPatch{ 0xE8, 0, 0, 0, 0 };
		const auto displacement = static_cast<std::int32_t>(displacement64);
		std::memcpy(callPatch.data() + 1, &displacement, sizeof(displacement));
		return REL::WriteSafeData(patchAddress, callPatch);
	}

	HMODULE FindENBModule()
	{
		static HMODULE cached = nullptr;
		if (cached) {
			return cached;
		}

		DWORD cbNeeded = 0;
		std::array<HMODULE, 1000> modules{};
		if (!EnumProcessModules(
				GetCurrentProcess(),
				modules.data(),
				static_cast<DWORD>(modules.size() * sizeof(HMODULE)),
				&cbNeeded)) {
			return nullptr;
		}

		const auto count = std::min<std::size_t>(modules.size(), cbNeeded / sizeof(HMODULE));
		for (std::size_t i = 0; i < count; ++i) {
			if (modules[i] && GetProcAddress(modules[i], "ENBGetSDKVersion")) {
				cached = modules[i];
				break;
			}
		}
		return cached;
	}

	bool TryGetSettingsWriteTime(FILETIME& a_writeTime)
	{
		WIN32_FILE_ATTRIBUTE_DATA data{};
		if (!GetFileAttributesExA(kSettingsPath, GetFileExInfoStandard, &data)) {
			return false;
		}

		a_writeTime = data.ftLastWriteTime;
		return true;
	}

	void RememberSettingsWriteTime()
	{
		FILETIME writeTime{};
		if (TryGetSettingsWriteTime(writeTime)) {
			g_lastSettingsWriteTime = writeTime;
			g_lastSettingsFileExists = true;
			g_hasLastSettingsWriteTime = true;
		} else {
			g_lastSettingsWriteTime = {};
			g_lastSettingsFileExists = false;
			g_hasLastSettingsWriteTime = true;
		}
	}

	bool SettingsFileChangedSinceLastLoad()
	{
		FILETIME writeTime{};
		if (!TryGetSettingsWriteTime(writeTime)) {
			return !g_hasLastSettingsWriteTime || g_lastSettingsFileExists;
		}

		return !g_hasLastSettingsWriteTime || !g_lastSettingsFileExists || CompareFileTime(&writeTime, &g_lastSettingsWriteTime) != 0;
	}

	float* GetGlobalDynamicWidthRatio()
	{
		static REL::Relocation<float*> ratio{
			REL::ID {
				1361955,
				2666748
			}
		};
		return ratio.get();
	}

	float* GetGlobalDynamicHeightRatio()
	{
		static REL::Relocation<float*> ratio{
			REL::ID {
				681244,
				2666749
			}
		};
		return ratio.get();
	}

	struct DynamicResolutionRatios
	{
		float width{ 1.0f };
		float height{ 1.0f };
	};

	DynamicResolutionRatios GetDynamicResolutionRatios()
	{
		return {
			*GetGlobalDynamicWidthRatio(),
			*GetGlobalDynamicHeightRatio()
		};
	}

	bool IsDynamicResolutionScaled()
	{
		if (ENBRenderDomain::Get().Active()) {
			return false;
		}
		const auto ratios = GetDynamicResolutionRatios();
		return ratios.width != 1.0f || ratios.height != 1.0f;
	}

	void SetDynamicResolutionRatio(RE::BSGraphics::RenderTargetManager* a_renderTargetManager, float a_widthRatio, float a_heightRatio)
	{
		if (a_renderTargetManager) {
			// RenderTargetManager's tail layout is not ABI-stable: AE moves the
			// ratio fields and active flag independently of the logical RT table.
			auto* const managerBytes = reinterpret_cast<std::byte*>(a_renderTargetManager);
			const bool isOG = REX::FModule::IsRuntimeOG();
			*reinterpret_cast<float*>(managerBytes + (isOG ? kDynamicWidthRatioOffsetOG : kDynamicWidthRatioOffsetAE)) = a_widthRatio;
			*reinterpret_cast<float*>(managerBytes + (isOG ? kDynamicHeightRatioOffsetOG : kDynamicHeightRatioOffsetAE)) = a_heightRatio;
			*reinterpret_cast<bool*>(managerBytes + (isOG ? kDynamicResolutionActiveOffsetOG : kDynamicResolutionActiveOffsetAE)) =
				a_widthRatio != 1.0f || a_heightRatio != 1.0f;
		}

		*GetGlobalDynamicWidthRatio() = a_widthRatio;
		*GetGlobalDynamicHeightRatio() = a_heightRatio;
	}

	float GetUpscaleRatioFromQualityMode(uint a_qualityMode)
	{
		switch (a_qualityMode) {
		case 0:
			return 1.0f;
		case 1:
			return 1.5f;
		case 2:
			return 1.7f;
		case 3:
			return 2.0f;
		case 4:
			return 3.0f;
		default:
			return 1.5f;
		}
	}

	uint GetEffectiveQualityMode(Upscaling::UpscaleMethod a_upscaleMethod, uint a_qualityMode)
	{
		(void)a_upscaleMethod;
		return ENBRenderDomain::Get().Active() ? ENBRenderDomain::Get().Quality() : a_qualityMode;
	}

	const char* FeatureRequestName(Upscaling::FeatureRequest a_feature)
	{
		switch (a_feature) {
		case Upscaling::FeatureRequest::kDLSS:
			return "DLSS";
		case Upscaling::FeatureRequest::kFSR:
			return Upscaling::GetSingleton()->settings.upscaleMethodPreference == static_cast<uint>(Upscaling::UpscaleMethod::kXeSS) ? "XeSS SR" : "FSR";
		case Upscaling::FeatureRequest::kDLSSG:
			return "DLSS-G";
		case Upscaling::FeatureRequest::kFSRFrameGeneration:
			return Upscaling::GetSingleton()->GetFGProviderName();
		default:
			return "unknown";
		}
	}

	uint64_t CurrentGameFrame()
	{
		static auto gameViewport = Util::State_GetSingleton();
		return gameViewport ? gameViewport->frameCount : 0;
	}

	uint64_t* GetTextureMemoryUpgradeLimit()
	{
		static REL::Relocation<uint64_t*> limit{
			REL::ID {
				610992,
				2666768
			}
		};
		return limit.get();
	}

	void ApplyTextureMemoryUpgradeReserve(bool a_enable = false)
	{
		const std::scoped_lock lock(g_textureMemoryReserveMutex);
		g_textureMemoryReserveEnabled |= a_enable;
		if (!g_textureMemoryReserveEnabled) {
			return;  // The engine initializes its limit before DataLoaded.
		}
		const auto* swap = DX12SwapChain::GetSingleton();
		DXGI_SWAP_CHAIN_DESC1 desc{};
		if (!swap->swapChain || FAILED(swap->swapChain->GetDesc1(&desc))) {
			return;
		}
		auto* upscaling = Upscaling::GetSingleton();
		const auto& settings = upscaling->settings;
		const auto& domain = ENBRenderDomain::Get();
		// Ignore temporary menu/occlusion suppression: those paths retain caches.
		auto method = static_cast<Upscaling::UpscaleMethod>(settings.upscaleMethodPreference);
		if (method == Upscaling::UpscaleMethod::kDLSS && !Streamline::GetSingleton()->featureDLSS) {
			method = Upscaling::UpscaleMethod::kFSR;
		}
		TextureMemoryReserve::Configuration config;
		config.width = desc.Width;
		config.height = desc.Height;
		config.renderWidth = desc.Width;
		config.renderHeight = desc.Height;
		config.slots = kDX12FrameCount;
		config.backbuffers = desc.BufferCount;
		config.enb = domain.Active();
		if (config.enb) {
			config.renderWidth = domain.Width();
			config.renderHeight = domain.Height();
		} else if (method != Upscaling::UpscaleMethod::kDisabled) {
			const auto ratio = GetUpscaleRatioFromQualityMode(settings.qualityMode);
			config.renderWidth = std::max(1u, static_cast<uint32_t>(desc.Width / ratio));
			config.renderHeight = std::max(1u, static_cast<uint32_t>(desc.Height / ratio));
		}
		switch (desc.Format) {
		case DXGI_FORMAT_R16G16B16A16_FLOAT:
		case DXGI_FORMAT_R16G16B16A16_UNORM:
		case DXGI_FORMAT_R16G16B16A16_TYPELESS: config.colorBytes = 8; break;
		case DXGI_FORMAT_R32G32B32A32_FLOAT: config.colorBytes = 16; break;
		default: config.colorBytes = 4; break; // RGBA8/BGRA8/RGB10A2
		}
		if (method == Upscaling::UpscaleMethod::kDLSS) config.sr = TextureMemoryReserve::SR::DLSS;
		if (method == Upscaling::UpscaleMethod::kFSR) config.sr = TextureMemoryReserve::SR::FSR;
		if (method == Upscaling::UpscaleMethod::kXeSS) config.sr = TextureMemoryReserve::SR::XeSS;
		if (upscaling->ShouldUseExternalFrameGeneration(false)) config.fg = upscaling->GetFGProvider() == Upscaling::FGProvider::XeSS ? TextureMemoryReserve::FG::XeSS : TextureMemoryReserve::FG::FSR;
		else if (upscaling->ShouldUseFrameGeneration(false)) config.fg = TextureMemoryReserve::FG::DLSS;
		config.generatedFrames = config.fg == TextureMemoryReserve::FG::XeSS ? XeSS::GetSingleton()->MaxGeneratedFrames() : (settings.dynamicMFGEnabled || settings.frameGenerationMode == 3) ?
			5u : std::min(settings.dlssgGeneratedFrames, 4u) + 1;
		config.nrPasses = config.sr != TextureMemoryReserve::SR::None && settings.dlssNREnabled && upscaling->IsNRSupported() ?
			std::clamp(settings.dlssNRPassCount, 1u, 3u) : 0;
		config.nrAfterSR = settings.dlssNRPosition == 1;
		config.sharpen = settings.sharpness > 0.0f;
		config.reshadeDepth = ReShadeDepth::IsActive();
		config.retainedNRBytes = Streamline::GetSingleton()->GetRetainedNRMemoryEstimate();
		const auto allocationBytes = [&](ID3D12Resource* resource) -> uint64_t {
			if (!resource) return 0;
			const auto desc = resource->GetDesc();
			const auto info = swap->GetD3D12Device()->GetResourceAllocationInfo(0, 1, &desc);
			return info.SizeInBytes == UINT64_MAX ? 0 : info.SizeInBytes;
		};
		for (size_t i = 0; i < kDX12FrameCount; ++i) {
			config.retainedNRBytes += allocationBytes(upscaling->nrMotionD3D12[i].get());
			config.retainedNRBytes += allocationBytes(upscaling->nrDepthD3D12[i].get());
			// DLSS's raw guides are included in its SR estimate; other SR
			// methods retain a separate raw copy specifically for NR.
			if (config.sr != TextureMemoryReserve::SR::DLSS) {
				config.retainedNRBytes += allocationBytes(upscaling->dlssMotionVectorD3D12[i].get());
				config.retainedNRBytes += allocationBytes(upscaling->dlssDepthD3D12[i].get());
			}
			config.retainedNRColorBytes += allocationBytes(upscaling->dlssSharpenedD3D12[i].get());
		}
		const auto estimate = TextureMemoryReserve::Calculate(config);
		const auto extraReserve = std::min(settings.extraVRAMBudgetMB, 2048u) * TextureMemoryReserve::MiB;
		const auto reserve = estimate.reserve + extraReserve;
		static uint64_t pendingDecrease = 0, pendingSince = 0;
		if (reserve >= g_textureMemoryRequestedReserve) pendingDecrease = 0;
		auto* limit = GetTextureMemoryUpgradeLimit();
		if (!limit || !*limit || !reserve ||
			(g_textureMemoryReserveApplied && reserve == g_textureMemoryRequestedReserve)) {
			return;
		}

		if (!g_textureMemoryReserveApplied) {
			g_textureMemoryOriginalLimit = *limit;
		}
		// Raise headroom immediately; don't return budget during resource retirement
		// or rapid option toggles. This is hysteresis, not a GPU lifetime guarantee.
		if (g_textureMemoryReserveApplied && reserve < g_textureMemoryRequestedReserve) {
			const auto now = GetTickCount64();
			if (pendingDecrease != reserve || !upscaling->deferredResourceReleases.empty()) {
				pendingDecrease = reserve;
				pendingSince = now;
			}
			if (now - pendingSince < 5000) return;
		}
		pendingDecrease = 0;
		// Recompute from the unmodified engine limit, never subtract twice.
		const auto originalLimit = g_textureMemoryOriginalLimit;
		const auto reservedLimit = TextureMemoryReserve::UpgradeLimit(originalLimit, estimate.reserve, extraReserve);

		*limit = reservedLimit;
		g_textureMemoryReserveApplied = true;
		g_textureMemoryRequestedReserve = reserve;
		logger::info(
			"[Upscaling] Texture memory upgrade limit {} -> {} MiB; output={}x{} render={}x{} format={} reserve={} MiB (automatic={} extra={}) applied={} MiB; estimates resident/SR/FG/NR/UI/depth={}/{}/{}/{}/{}/{} MiB (automatic cap=2048)",
			originalLimit / (1024ull * 1024ull),
			reservedLimit / (1024ull * 1024ull),
			desc.Width, desc.Height, config.renderWidth, config.renderHeight, static_cast<uint32_t>(desc.Format),
			reserve / TextureMemoryReserve::MiB,
			estimate.reserve / TextureMemoryReserve::MiB,
			extraReserve / TextureMemoryReserve::MiB,
			(originalLimit - reservedLimit) / TextureMemoryReserve::MiB,
			estimate.resident / TextureMemoryReserve::MiB, estimate.sr / TextureMemoryReserve::MiB,
			estimate.fg / TextureMemoryReserve::MiB, estimate.nr / TextureMemoryReserve::MiB,
			estimate.ui / TextureMemoryReserve::MiB, estimate.depth / TextureMemoryReserve::MiB);
	}

	float Halton(uint32_t a_index, uint32_t a_base)
	{
		float result = 0.0f;
		float fraction = 1.0f;
		while (a_index > 0) {
			fraction /= static_cast<float>(a_base);
			result += fraction * static_cast<float>(a_index % a_base);
			a_index /= a_base;
		}
		return result;
	}

	uint32_t GetJitterPhaseCount(uint32_t a_renderWidth, uint32_t a_displayWidth)
	{
		if (a_renderWidth == 0 || a_displayWidth == 0) {
			return 1;
		}

		const auto scale = static_cast<float>(a_displayWidth) / static_cast<float>(a_renderWidth);
		return std::max<uint32_t>(1, static_cast<uint32_t>(std::ceil(8.0f * scale * scale)));
	}

	void GetJitterOffset(float* a_outX, float* a_outY, uint32_t a_frameCount, uint32_t a_phaseCount)
	{
		if (!a_outX || !a_outY) {
			return;
		}

		a_phaseCount = std::max<uint32_t>(1, a_phaseCount);
		const auto phase = (a_frameCount % a_phaseCount) + 1;
		*a_outX = Halton(phase, 2) - 0.5f;
		*a_outY = Halton(phase, 3) - 0.5f;
	}

	bool SharedTextureMatches(const std::unique_ptr<Texture2D>& a_texture, const D3D11_TEXTURE2D_DESC& a_desc)
	{
		if (!a_texture || !a_texture->resource) {
			return false;
		}

		const auto& currentDesc = a_texture->desc;
		return currentDesc.Width == a_desc.Width &&
			currentDesc.Height == a_desc.Height &&
			currentDesc.MipLevels == a_desc.MipLevels &&
			currentDesc.ArraySize == a_desc.ArraySize &&
			currentDesc.Format == a_desc.Format &&
			currentDesc.SampleDesc.Count == a_desc.SampleDesc.Count &&
			currentDesc.SampleDesc.Quality == a_desc.SampleDesc.Quality &&
			currentDesc.Usage == a_desc.Usage &&
			currentDesc.BindFlags == a_desc.BindFlags &&
			currentDesc.CPUAccessFlags == a_desc.CPUAccessFlags &&
			currentDesc.MiscFlags == a_desc.MiscFlags;
	}

	void EnsureTextureSRV(Texture2D& texture)
	{
		if (texture.srv) return;
		D3D11_SHADER_RESOURCE_VIEW_DESC view{};
		view.Format = texture.desc.Format;
		view.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
		view.Texture2D.MipLevels = 1;
		texture.CreateSRV(view);
	}

	void EnsureTexture2D(
		D3D11_TEXTURE2D_DESC a_desc,
		std::unique_ptr<Texture2D>& a_texture,
		bool a_createSRV,
		bool a_createUAV,
		bool a_createRTV = false)
	{
		a_desc.Usage = D3D11_USAGE_DEFAULT;
		a_desc.CPUAccessFlags = 0;

		if (!SharedTextureMatches(a_texture, a_desc)) {
			a_texture = std::make_unique<Texture2D>(a_desc);
		}

		if (a_createSRV) EnsureTextureSRV(*a_texture);

		if (a_createUAV && !a_texture->uav) {
			D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
			uavDesc.Format = a_desc.Format;
			uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
			uavDesc.Texture2D.MipSlice = 0;
			a_texture->CreateUAV(uavDesc);
		}

		if (a_createRTV && !a_texture->rtv) {
			D3D11_RENDER_TARGET_VIEW_DESC rtvDesc{};
			rtvDesc.Format = a_desc.Format;
			rtvDesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
			rtvDesc.Texture2D.MipSlice = 0;
			a_texture->CreateRTV(rtvDesc);
		}
	}

	void EnsureSharedD3D12Texture(
		Upscaling* a_upscaling,
		D3D11_TEXTURE2D_DESC a_desc,
		std::unique_ptr<Texture2D>& a_texture,
		winrt::com_ptr<ID3D12Resource>& a_d3d12Resource,
		bool a_createUAV,
		bool a_nrOnly = false)
	{
		a_desc.Usage = D3D11_USAGE_DEFAULT;
		a_desc.CPUAccessFlags = 0;
		a_desc.MiscFlags |= D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;

		if (SharedTextureMatches(a_texture, a_desc) && a_d3d12Resource) {
			return;
		}

		// NR-only motion/depth guides are not tagged to a frame-generation SDK.
		// Keep their old allocations until both submitted API fences complete,
		// rather than draining the entire interop pipeline once per descriptor.
		// NGX feature recreation and resize teardown retain their explicit drains.
		a_upscaling->RetireSharedD3D12Texture(a_texture, a_d3d12Resource, !a_nrOnly);
		a_texture = std::make_unique<Texture2D>(a_desc);

		if (a_createUAV) {
			D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
			uavDesc.Format = a_desc.Format;
			uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
			uavDesc.Texture2D.MipSlice = 0;
			a_texture->CreateUAV(uavDesc);
		}

		winrt::com_ptr<IDXGIResource1> dxgiResource;
		DX::ThrowIfFailed(a_texture->resource->QueryInterface(IID_PPV_ARGS(dxgiResource.put())));

		HANDLE sharedHandle = nullptr;
		DX::ThrowIfFailed(dxgiResource->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &sharedHandle));
		const auto openResult = DX12SwapChain::GetSingleton()->GetD3D12Device()->OpenSharedHandle(sharedHandle, IID_PPV_ARGS(a_d3d12Resource.put()));
		CloseHandle(sharedHandle);
		DX::ThrowIfFailed(openResult);
	}

	void ClearDLSSGComputeBindings(ID3D11DeviceContext* a_context)
	{
		ID3D11Buffer* nullBuffer = nullptr;
		a_context->CSSetConstantBuffers(0, 1, &nullBuffer);

		ID3D11ShaderResourceView* views[1] = { nullptr };
		a_context->CSSetShaderResources(0, ARRAYSIZE(views), views);

		ID3D11UnorderedAccessView* uavs[1] = { nullptr };
		a_context->CSSetUnorderedAccessViews(0, ARRAYSIZE(uavs), uavs, nullptr);

		ID3D11ComputeShader* shader = nullptr;
		a_context->CSSetShader(shader, nullptr, 0);
	}

	constexpr std::array<std::uint32_t, 2> kBokehTransientTargets{ 84, 85 };
	constexpr std::uint32_t kInvalidRenderTarget = std::numeric_limits<std::uint32_t>::max();

	thread_local std::uint32_t g_proxyImageSpaceDimensionsDepth = 0;
	thread_local std::uint32_t g_bokehProxyScopeDepth = 0;

	struct BokehProxyRenderTarget
	{
		winrt::com_ptr<ID3D11Texture2D> texture;
		winrt::com_ptr<ID3D11Texture2D> copyTexture;
		winrt::com_ptr<ID3D11RenderTargetView> rtView;
		winrt::com_ptr<ID3D11ShaderResourceView> srView;
		winrt::com_ptr<ID3D11ShaderResourceView> copySRView;
		winrt::com_ptr<ID3D11UnorderedAccessView> uaView;

		[[nodiscard]] RE::BSGraphics::RenderTarget GetGameTarget() const
		{
			return {
				reinterpret_cast<REX::W32::ID3D11Texture2D*>(texture.get()),
				reinterpret_cast<REX::W32::ID3D11Texture2D*>(copyTexture.get()),
				reinterpret_cast<REX::W32::ID3D11RenderTargetView*>(rtView.get()),
				reinterpret_cast<REX::W32::ID3D11ShaderResourceView*>(srView.get()),
				reinterpret_cast<REX::W32::ID3D11ShaderResourceView*>(copySRView.get()),
				reinterpret_cast<REX::W32::ID3D11UnorderedAccessView*>(uaView.get())
			};
		}
	};

	struct BokehPhysicalTargetOverride
	{
		std::uint32_t physicalIndex{ kInvalidRenderTarget };
		RE::BSGraphics::RenderTarget original{};
	};

	std::array<BokehProxyRenderTarget, kBokehTransientTargets.size()> g_bokehProxyTargets;
	thread_local std::array<BokehPhysicalTargetOverride, kBokehTransientTargets.size()> g_bokehTargetOverrides;

	[[nodiscard]] std::uint32_t GetPhysicalRenderTargetIndex(
		RE::BSGraphics::RenderTargetManager* a_manager,
		std::uint32_t a_logicalIndex)
	{
		// AE added three RenderTargetProperties entries before the ID table.
		// The CommonLib structure currently describes the OG 0xDC4 layout.
		const auto idTableOffset = REX::FModule::IsRuntimeOG() ? 0xDC4u : 0xDF4u;
		const auto* idTable = reinterpret_cast<const std::uint32_t*>(
			reinterpret_cast<const std::byte*>(a_manager) + idTableOffset);
		return idTable[a_logicalIndex];
	}

	[[nodiscard]] bool HasMatchingBokehProxy(
		const BokehProxyRenderTarget& a_proxy,
		const RE::BSGraphics::RenderTarget& a_source,
		const D3D11_TEXTURE2D_DESC& a_desiredDesc)
	{
		if (!a_proxy.texture ||
			static_cast<bool>(a_proxy.copyTexture) != (a_source.copyTexture != nullptr) ||
			static_cast<bool>(a_proxy.rtView) != (a_source.rtView != nullptr) ||
			static_cast<bool>(a_proxy.srView) != (a_source.srView != nullptr) ||
			static_cast<bool>(a_proxy.copySRView) != (a_source.copySRView != nullptr) ||
			static_cast<bool>(a_proxy.uaView) != (a_source.uaView != nullptr)) {
			return false;
		}

		D3D11_TEXTURE2D_DESC proxyDesc{};
		a_proxy.texture->GetDesc(&proxyDesc);
		return std::memcmp(&proxyDesc, &a_desiredDesc, sizeof(proxyDesc)) == 0;
	}

	[[nodiscard]] bool CreateBokehProxyRenderTarget(
		std::size_t a_slot,
		const RE::BSGraphics::RenderTarget& a_source,
		std::uint32_t a_width,
		std::uint32_t a_height)
	{
		if (a_slot >= g_bokehProxyTargets.size() || !a_source.texture || a_width == 0 || a_height == 0) {
			return false;
		}

		auto* sourceTexture = reinterpret_cast<ID3D11Texture2D*>(a_source.texture);
		D3D11_TEXTURE2D_DESC textureDesc{};
		sourceTexture->GetDesc(&textureDesc);
		textureDesc.Width = a_width;
		textureDesc.Height = a_height;

		if (HasMatchingBokehProxy(g_bokehProxyTargets[a_slot], a_source, textureDesc)) {
			return true;
		}

		static auto* rendererData = RE::BSGraphics::GetRendererData();
		auto* device = reinterpret_cast<ID3D11Device*>(rendererData->device);
		if (!device) {
			return false;
		}

		BokehProxyRenderTarget proxy;
		auto result = device->CreateTexture2D(&textureDesc, nullptr, proxy.texture.put());
		if (FAILED(result)) {
			logger::warn(
				"[Upscaling] Failed to create Bokeh RT{} proxy texture {}x{}: 0x{:08X}",
				kBokehTransientTargets[a_slot],
				a_width,
				a_height,
				static_cast<std::uint32_t>(result));
			return false;
		}

		if (a_source.rtView) {
			D3D11_RENDER_TARGET_VIEW_DESC viewDesc{};
			reinterpret_cast<ID3D11RenderTargetView*>(a_source.rtView)->GetDesc(&viewDesc);
			result = device->CreateRenderTargetView(proxy.texture.get(), &viewDesc, proxy.rtView.put());
			if (FAILED(result)) {
				return false;
			}
		}

		if (a_source.srView) {
			D3D11_SHADER_RESOURCE_VIEW_DESC viewDesc{};
			reinterpret_cast<ID3D11ShaderResourceView*>(a_source.srView)->GetDesc(&viewDesc);
			result = device->CreateShaderResourceView(proxy.texture.get(), &viewDesc, proxy.srView.put());
			if (FAILED(result)) {
				return false;
			}
		}

		if (a_source.uaView) {
			D3D11_UNORDERED_ACCESS_VIEW_DESC viewDesc{};
			reinterpret_cast<ID3D11UnorderedAccessView*>(a_source.uaView)->GetDesc(&viewDesc);
			result = device->CreateUnorderedAccessView(proxy.texture.get(), &viewDesc, proxy.uaView.put());
			if (FAILED(result)) {
				return false;
			}
		}

		if (a_source.copyTexture) {
			D3D11_TEXTURE2D_DESC copyDesc{};
			reinterpret_cast<ID3D11Texture2D*>(a_source.copyTexture)->GetDesc(&copyDesc);
			copyDesc.Width = a_width;
			copyDesc.Height = a_height;
			result = device->CreateTexture2D(&copyDesc, nullptr, proxy.copyTexture.put());
			if (FAILED(result)) {
				return false;
			}

			if (a_source.copySRView) {
				D3D11_SHADER_RESOURCE_VIEW_DESC viewDesc{};
				reinterpret_cast<ID3D11ShaderResourceView*>(a_source.copySRView)->GetDesc(&viewDesc);
				result = device->CreateShaderResourceView(proxy.copyTexture.get(), &viewDesc, proxy.copySRView.put());
				if (FAILED(result)) {
					return false;
				}
			}
		}

#ifndef NDEBUG
		const auto debugName = std::format("Bokeh RT{} proxy", kBokehTransientTargets[a_slot]);
		proxy.texture->SetPrivateData(
			WKPDID_D3DDebugObjectName,
			static_cast<UINT>(debugName.size()),
			debugName.data());
#endif

		g_bokehProxyTargets[a_slot] = std::move(proxy);
		return true;
	}

	void OverrideBokehTransientTarget(
		RE::BSGraphics::RenderTargetManager* a_manager,
		std::uint32_t a_logicalIndex)
	{
		if (g_bokehProxyScopeDepth == 0 || !a_manager) {
			return;
		}

		const auto target = std::find(
			kBokehTransientTargets.begin(),
			kBokehTransientTargets.end(),
			a_logicalIndex);
		if (target == kBokehTransientTargets.end()) {
			return;
		}

		const auto slot = static_cast<std::size_t>(target - kBokehTransientTargets.begin());
		if (g_bokehTargetOverrides[slot].physicalIndex != kInvalidRenderTarget) {
			return;
		}

		static auto* rendererData = RE::BSGraphics::GetRendererData();
		const auto physicalIndex = GetPhysicalRenderTargetIndex(a_manager, a_logicalIndex);
		if (physicalIndex == kInvalidRenderTarget || physicalIndex >= std::size(rendererData->renderTargets)) {
			return;
		}

		auto& physicalTarget = rendererData->renderTargets[physicalIndex];
		const auto& properties = a_manager->renderTargetData[a_logicalIndex];
		if (!CreateBokehProxyRenderTarget(slot, physicalTarget, properties.width, properties.height)) {
			return;
		}

		D3D11_TEXTURE2D_DESC physicalDesc{};
		reinterpret_cast<ID3D11Texture2D*>(physicalTarget.texture)->GetDesc(&physicalDesc);
		if (physicalDesc.Width == properties.width && physicalDesc.Height == properties.height) {
			return;
		}

		g_bokehTargetOverrides[slot].physicalIndex = physicalIndex;
		g_bokehTargetOverrides[slot].original = physicalTarget;
		physicalTarget = g_bokehProxyTargets[slot].GetGameTarget();
	}

	void ResetBokehTransientTargets()
	{
		static auto* rendererData = RE::BSGraphics::GetRendererData();
		for (std::size_t slot = g_bokehTargetOverrides.size(); slot-- > 0;) {
			auto& targetOverride = g_bokehTargetOverrides[slot];
			if (targetOverride.physicalIndex == kInvalidRenderTarget ||
				targetOverride.physicalIndex >= std::size(rendererData->renderTargets)) {
				targetOverride = {};
				continue;
			}

			auto& physicalTarget = rendererData->renderTargets[targetOverride.physicalIndex];
			if (physicalTarget.texture == g_bokehProxyTargets[slot].GetGameTarget().texture) {
				physicalTarget = targetOverride.original;
			}
			targetOverride = {};
		}
	}

	class ScopedBokehProxyTargets
	{
	public:
		ScopedBokehProxyTargets() : active_(g_proxyImageSpaceDimensionsDepth != 0)
		{
			if (active_) {
				++g_bokehProxyScopeDepth;
			}
		}

		~ScopedBokehProxyTargets()
		{
			if (!active_ || g_bokehProxyScopeDepth == 0) {
				return;
			}

			if (--g_bokehProxyScopeDepth == 0) {
				ResetBokehTransientTargets();
			}
		}

	private:
		bool active_{ false };
	};

	ID3DBlob* CompileInlineShader(const char* a_source, const char* a_entry, const char* a_target)
	{
		constexpr uint32_t flags = D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3;
		winrt::com_ptr<ID3DBlob> shader;
		winrt::com_ptr<ID3DBlob> errors;
		const auto result = D3DCompile(
			a_source,
			std::strlen(a_source),
			nullptr,
			nullptr,
			nullptr,
			a_entry,
			a_target,
			flags,
			0,
			shader.put(),
			errors.put());
		if (FAILED(result)) {
			logger::warn("[Upscaling] Inline shader compilation failed:\n{}", errors ? static_cast<char*>(errors->GetBufferPointer()) : "Unknown error");
			return nullptr;
		}

		return shader.detach();
	}
}

namespace
{
	// Render-domain allocation size published for the proxy image-space range.
	// BSGraphics::State is shared with UI/job threads (LooksMenu face pick,
	// VATS/console mouse picks), so it must never be shrunk transiently.
	struct ProxyImageSpaceDimensions
	{
		float widthScale{ 1.0f };   // proxy width / State backBufferWidth
		float heightScale{ 1.0f };  // proxy height / State backBufferHeight
		float fullWidth{ 0.0f };
		float fullHeight{ 0.0f };
	};
	thread_local ProxyImageSpaceDimensions g_proxyImageSpaceDimensions;

	std::uintptr_t g_bokehRenderBegin = 0;
	std::uintptr_t g_bokehRenderEnd = 0;

	[[nodiscard]] bool IsBokehRenderCaller(const void* a_returnAddress)
	{
		const auto address = reinterpret_cast<std::uintptr_t>(a_returnAddress);
		return g_bokehRenderBegin != 0 && address > g_bokehRenderBegin && address < g_bokehRenderEnd;
	}
}

class ScopedProxyImageSpaceDimensions
{
public:
	ScopedProxyImageSpaceDimensions(
		const RE::BSGraphics::State* a_state,
		float a_widthRatio,
		float a_heightRatio)
	{
		if (!a_state || !(a_widthRatio > 0.0f && a_widthRatio <= 1.0f) ||
			!(a_heightRatio > 0.0f && a_heightRatio <= 1.0f) ||
			(a_widthRatio == 1.0f && a_heightRatio == 1.0f) ||
			a_state->backBufferWidth == 0 || a_state->backBufferHeight == 0) {
			return;
		}

		previous_ = g_proxyImageSpaceDimensions;
		g_proxyImageSpaceDimensions.widthScale =
			static_cast<float>(ScaleDimension(a_state->backBufferWidth, a_widthRatio)) /
			static_cast<float>(a_state->backBufferWidth);
		g_proxyImageSpaceDimensions.heightScale =
			static_cast<float>(ScaleDimension(a_state->backBufferHeight, a_heightRatio)) /
			static_cast<float>(a_state->backBufferHeight);
		g_proxyImageSpaceDimensions.fullWidth = static_cast<float>(a_state->backBufferWidth);
		g_proxyImageSpaceDimensions.fullHeight = static_cast<float>(a_state->backBufferHeight);
		++g_proxyImageSpaceDimensionsDepth;
		active_ = true;
	}

	~ScopedProxyImageSpaceDimensions()
	{
		if (!active_) {
			return;
		}

		g_proxyImageSpaceDimensions = previous_;
		if (g_proxyImageSpaceDimensionsDepth != 0) {
			--g_proxyImageSpaceDimensionsDepth;
		}
	}

	ScopedProxyImageSpaceDimensions(const ScopedProxyImageSpaceDimensions&) = delete;
	ScopedProxyImageSpaceDimensions& operator=(const ScopedProxyImageSpaceDimensions&) = delete;

private:
	static std::uint32_t ScaleDimension(std::uint32_t a_dimension, float a_ratio)
	{
		return std::max(1u, static_cast<std::uint32_t>(static_cast<float>(a_dimension) * a_ratio));
	}

	ProxyImageSpaceDimensions previous_{};
	bool active_{ false };
};

/**
 * @brief Bokeh DOF derives pixel constant row 1 (2/w, 1.147/w, 1.638/h) and
 * vertex constant row 0 from the frame size. OG reads State.backBufferWidth/Height,
 * which stays display-sized. AE reads RenderTargetManager.renderTargetData[1], which
 * OverrideRenderTargets has already shrunk, so rescaling it again would zoom the scene.
 * Rescale only constants that still hold the full size, and only for calls made by
 * Bokeh::Render while the proxy range is active, instead of mutating the shared State.
 */
struct ImageSpaceShaderParam_SetPixelConstant_BokehProxy
{
	static void thunk(void* This, int a_row, float a_x, float a_y, float a_z, float a_w)
	{
		if (a_row == 1 && g_bokehProxyScopeDepth != 0 && IsBokehRenderCaller(_ReturnAddress())) {
			const auto& dims = g_proxyImageSpaceDimensions;
			if (a_x * dims.fullWidth < 2.001f) {
				a_x /= dims.widthScale;
				a_y /= dims.widthScale;
				a_z /= dims.heightScale;
			}
		}
		func(This, a_row, a_x, a_y, a_z, a_w);
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

struct ImageSpaceShaderParam_SetVertexConstant_BokehProxy
{
	static void thunk(void* This, int a_row, float a_x, float a_y, float a_z, float a_w)
	{
		if (a_row == 0 && g_bokehProxyScopeDepth != 0 && IsBokehRenderCaller(_ReturnAddress())) {
			const auto& dims = g_proxyImageSpaceDimensions;
			if (a_x == dims.fullWidth && a_y == dims.fullHeight) {
				a_x *= dims.widthScale;
				a_y *= dims.heightScale;
				a_z *= dims.widthScale;
				a_w *= dims.heightScale;
			}
		}
		func(This, a_row, a_x, a_y, a_z, a_w);
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

/**
 * @brief Keep LooksMenu's face pick inside the window it projects through.
 *
 * ThrowPick runs on a job thread and reads LooksMenu::CursorLocation and the shared
 * State back-buffer size independently. MoveSculptCursor stores the raw cursor before
 * clamping it, and ENB's native UI pass swaps State between scene and display sizes, so
 * the pair can disagree. NiCamera::WindowPointToRay then returns false without writing
 * the ray, and PickFaceRegion walks uninitialized stack data.
 */
struct LooksMenu_ThrowPick_WindowPointToRay
{
	static bool thunk(void* a_camera, std::int32_t a_x, std::int32_t a_y, RE::NiPoint3& a_origin, RE::NiPoint3& a_direction, float a_width, float a_height)
	{
		if (a_width >= 1.0f && a_height >= 1.0f) {
			a_x = std::clamp(a_x, 0, static_cast<std::int32_t>(a_width) - 1);
			a_y = std::clamp(a_y, 0, static_cast<std::int32_t>(a_height) - 1);
		}
		if (func(a_camera, a_x, a_y, a_origin, a_direction, a_width, a_height)) {
			return true;
		}
		// Still out of range (no usable window size): give PickFaceRegion a ray that hits nothing.
		a_origin = {};
		a_direction = {};
		return false;
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

/** @brief Replace Bokeh's transient pooled targets after the engine resolves their physical slots. */
struct BSGraphics_RenderTargetManager_AcquireRenderTarget_BokehProxy
{
	static void thunk(RE::BSGraphics::RenderTargetManager* This, int a_target)
	{
		func(This, a_target);
		if (a_target >= 0) {
			OverrideBokehTransientTarget(This, static_cast<std::uint32_t>(a_target));
		}
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

/** @brief Limit transient target replacement to the Bokeh effect's four passes. */
struct ImageSpaceEffectBokehDepthOfField_Render_BokehProxy
{
	static void thunk(void* This, RE::BSTriShape* a_geometry, std::uint32_t a_param, void* a_effectDesc)
	{
		const ScopedBokehProxyTargets proxyTargets;
		func(This, a_geometry, a_param, a_effectDesc);
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

/** @brief Hook to fix outline thickness in VATs shader*/
struct ImageSpaceEffectVatsTarget_UpdateParams_SetPixelConstant
{
	static void thunk(struct ImageSpaceShaderParam* This, int row, float x, float y, float z, float w)
	{
		func(This, row, x * originalDynamicHeightRatio, y * originalDynamicWidthRatio, z, w);
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

/** @brief Hook to fix dynamic resolution and jitter in post processing shaders */
struct DrawWorld_Imagespace_RenderEffectRange
{
	static void thunk(RE::BSGraphics::RenderTargetManager* This, uint a2, uint a3, uint a4, uint a5)
	{
		FrameTiming::CpuScope cpu("World.EarlyImageSpace");
		FrameTiming::Gpu11Scope gpu("World.EarlyImageSpace");
		auto upscaling = Upscaling::GetSingleton();

		static auto renderTargetManager = Util::RenderTargetManager_GetSingleton();
		static auto gameViewport = Util::State_GetSingleton();

		const bool requiresOverride = IsDynamicResolutionScaled();

		auto originalOffsetX = gameViewport->offsetX;
		auto originalOffsetY = gameViewport->offsetY;

		// Disable removal of jitter in some passes
		if (upscaling->upscaleMethod != Upscaling::UpscaleMethod::kDisabled){
			gameViewport->offsetX = originalOffsetX;
			gameViewport->offsetY = originalOffsetY;
		}

		const auto ratios = GetDynamicResolutionRatios();
		originalDynamicHeightRatio = ratios.height;
		originalDynamicWidthRatio = ratios.width;
		const auto frameDynamicHeightRatio = originalDynamicHeightRatio;
		const auto frameDynamicWidthRatio = originalDynamicWidthRatio;

		if (requiresOverride) {
			// Preserve the original non-ENB dynamic-resolution path.
			func(This, 0, 3, 1, 1);

			upscaling->OverrideRenderTargets({ 1, 4, 29, 16 });
			// The wrist Pip-Boy arm is drawn after HBAO made this frame's copy. Without a
			// fresh one, depth of field sees the background there and blurs the arm.
			upscaling->OverrideDepth(true, true);
			SetDynamicResolutionRatio(renderTargetManager, 1.0f, 1.0f);

			{
				// The proxy targets and their RenderTargetProperties are render-sized.
				// Within effects 4..13 only Bokeh DOF reads State's allocation size
				// directly; its constants are rescaled by the SetPixel/VertexConstant
				// hooks. State itself stays untouched because UI/job threads read it.
				const ScopedProxyImageSpaceDimensions proxyDimensions(
					gameViewport,
					frameDynamicWidthRatio,
					frameDynamicHeightRatio);
				func(This, 4, 13, 1, 1);
			}
			upscaling->ResetDepth();
			upscaling->ResetRenderTargets({ 1, 2, 4 });
			SetDynamicResolutionRatio(renderTargetManager, originalDynamicWidthRatio, originalDynamicHeightRatio);
		} else {
			func(This, a2, a3, a4, a5);
		}

		gameViewport->offsetX = originalOffsetX;
		gameViewport->offsetY = originalOffsetY;
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

// Capture world depth before SR with resolution-correct engine jitter removal.
static void CaptureReShadeDepthBeforeUpscale(uint targetIndex)
{
	if (!ReShadeDepth::IsActive()) return;
	const auto frame = static_cast<uint64_t>(Util::State_GetSingleton()->frameCount);
	auto* renderer = RE::BSGraphics::GetRendererData();
	if (!renderer || targetIndex >= std::size(renderer->renderTargets)) {
		ReShadeDepth::DiscardCapture(frame); return;
	}
	auto* srv = reinterpret_cast<ID3D11ShaderResourceView*>(renderer->renderTargets[targetIndex].srView);
	if (!srv) { ReShadeDepth::DiscardCapture(frame); return; }
	winrt::com_ptr<ID3D11Resource> resource;
	srv->GetResource(resource.put());
	auto color = resource.try_as<ID3D11Texture2D>();
	if (!color) { ReShadeDepth::DiscardCapture(frame); return; }
	D3D11_TEXTURE2D_DESC desc{};
	color->GetDesc(&desc);
	UINT width = desc.Width, height = desc.Height;
	if (!ENBRenderDomain::Get().Active()) {
		const auto& display = DX12SwapChain::GetSingleton()->swapChainDesc;
		if (width == display.Width && height == display.Height) {
			width = static_cast<UINT>(width * originalDynamicWidthRatio);
			height = static_cast<UINT>(height * originalDynamicHeightRatio);
		}
	}
	const auto depthIndex = Util::ResolveDepthStencilTarget(Util::DepthStencilTarget::kMain);
	auto* depth = depthIndex < std::size(renderer->depthStencilTargets) ?
		reinterpret_cast<ID3D11ShaderResourceView*>(renderer->depthStencilTargets[depthIndex].srViewDepth) : nullptr;
	const auto* upscaling = Upscaling::GetSingleton();
	float jitterU = 0.0f, jitterV = 0.0f;
	// Normalize by the resolution that generated jitter, not output pixels.
	// The depth CS maps this UV offset onto the source grid exactly once.
	if (upscaling->osdRenderSize.x > 0.0f && upscaling->osdRenderSize.y > 0.0f) {
		jitterU = upscaling->jitter.x / upscaling->osdRenderSize.x;
		jitterV = upscaling->jitter.y / upscaling->osdRenderSize.y;
	}
	ReShadeDepth::Capture(depth, width, height, jitterU, jitterV, frame);
}

/** @brief Hook to add alternative scaling method */
struct DrawWorld_Imagespace_LateRenderEffectRange
{
	static void thunk(RE::BSGraphics::RenderTargetManager* This, uint a2, uint a3, uint a4, uint a5)
	{
		FrameTiming::CpuScope cpu("World.LateImageSpace");
		FrameTiming::Gpu11Scope gpu("World.LateImageSpace");
		auto upscaling = Upscaling::GetSingleton();
		static auto renderTargetManager = Util::RenderTargetManager_GetSingleton();
		static auto gameViewport = Util::State_GetSingleton();

		const auto ratios = GetDynamicResolutionRatios();
		originalDynamicHeightRatio = ratios.height;
		originalDynamicWidthRatio = ratios.width;
		const auto frameDynamicHeightRatio = originalDynamicHeightRatio;
		const auto frameDynamicWidthRatio = originalDynamicWidthRatio;

		if (upscaling->upscaleMethod != Upscaling::UpscaleMethod::kDisabled &&
			IsDynamicResolutionScaled()) {
			upscaling->OverrideRenderTargets({ static_cast<int>(a4) });
			upscaling->OverrideDepth(true);
			SetDynamicResolutionRatio(renderTargetManager, 1.0f, 1.0f);
			{
				const ScopedProxyImageSpaceDimensions proxyDimensions(
					gameViewport,
					frameDynamicWidthRatio,
					frameDynamicHeightRatio);
				func(This, a2, a3, a4, a5);
			}
			upscaling->ResetDepth();
			upscaling->ResetRenderTargets({ static_cast<int>(a5) });
			SetDynamicResolutionRatio(renderTargetManager, originalDynamicWidthRatio, originalDynamicHeightRatio);
			CaptureReShadeDepthBeforeUpscale(a5);
			upscaling->Upscale(static_cast<int>(a5));
			return;
		}

		if (upscaling->upscaleMethod != Upscaling::UpscaleMethod::kDisabled) {
			func(This, a2, a3, a4, a5);
			CaptureReShadeDepthBeforeUpscale(a5);
			upscaling->Upscale(static_cast<int>(a5));
			return;
		}

		func(This, a2, a3, a4, a5);
		CaptureReShadeDepthBeforeUpscale(a5);
		// Set up the presenter before choosing the capture slot. Its guide
		// copies can then use the same submission as the completed UI.
		if (!upscaling->IsExternalFrameGenerationActive() ||
			DX12SwapChain::GetSingleton()->EnsureExternalFrameGenerationSwapChain()) {
			upscaling->CaptureDLSSGInputs(static_cast<int>(a5));
		}
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

/** @brief Hook to add alternative scaling method */
struct DrawWorld_Imagespace_SetUseDynamicResolutionViewportAsDefaultViewport
{
	static void thunk(RE::BSGraphics::RenderTargetManager* This, bool a_true)
	{
		func(This, a_true);
		if (ENBRenderDomain::Get().Active()) {
			// Both scene and late D3D11 UI stay in the same allocation domain.
			// Do not apply the legacy post-SR viewport override: it bypasses the
			// engine's cached viewport and is only needed by the split-size path.
			return;
		}

		static auto renderTargetManager = Util::RenderTargetManager_GetSingleton();

		const auto ratios = GetDynamicResolutionRatios();
		originalDynamicHeightRatio = ratios.height;
		originalDynamicWidthRatio = ratios.width;

		SetDynamicResolutionRatio(renderTargetManager, 1.0f, 1.0f);

		func(This, false);

		using SetCurrentViewportDefault_t = void (*)(RE::BSGraphics::RenderTargetManager*);
		static REL::Relocation<SetCurrentViewportDefault_t> setCurrentViewportDefault{ REL::ID{ 158420, 2277192 } };
		setCurrentViewportDefault(This);

		static auto rendererData = RE::BSGraphics::GetRendererData();
		static auto gameViewport = Util::State_GetSingleton();
		auto context = reinterpret_cast<ID3D11DeviceContext*>(rendererData->context);

		gameViewport->frameBufferViewport = {
			0.0f,
			static_cast<float>(gameViewport->screenWidth),
			0.0f,
			static_cast<float>(gameViewport->screenHeight)
		};

		D3D11_VIEWPORT viewport{};
		viewport.TopLeftX = 0.0f;
		viewport.TopLeftY = 0.0f;
		viewport.Width = static_cast<float>(gameViewport->screenWidth);
		viewport.Height = static_cast<float>(gameViewport->screenHeight);
		viewport.MinDepth = 0.0f;
		viewport.MaxDepth = 1.0f;
		context->RSSetViewports(1, &viewport);
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

/** @brief Hook for deferred pre-pass rendering with sampler state override */
struct DrawWorld_Render_PreUI_DeferredPrePass
{
	static void thunk(struct DrawWorld* This)
	{
		FrameTiming::CpuScope cpu("World.DeferredPrePass");
		FrameTiming::Gpu11Scope gpu("World.DeferredPrePass");
		auto upscaling = Upscaling::GetSingleton();
		upscaling->OverrideSamplerStates();
		func(This);
		upscaling->ResetSamplerStates();
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

/** @brief Hook for forward rendering pass with sampler state override and reactive mask generation */
struct DrawWorld_Render_PreUI_Forward
{
	static void thunk(struct DrawWorld* This)
	{
		FrameTiming::CpuScope cpu("World.Forward");
		FrameTiming::Gpu11Scope gpu("World.Forward");
		auto upscaling = Upscaling::GetSingleton();

		upscaling->OverrideSamplerStates();
		func(This);
		upscaling->ResetSamplerStates();

		auto fidelityFX = FidelityFX::GetSingleton();

		if (upscaling->upscaleMethod == Upscaling::UpscaleMethod::kFSR)
			fidelityFX->GenerateReactiveMask();
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

bool frameGenerationFirstPersonAlphaFix = false;

/** @brief Hook forward rendering to capture frame-generation motion/depth inputs */
struct DrawWorld_FrameGenerationForward
{
	static void thunk(void* This)
	{
		func(This);

		if (!frameGenerationFirstPersonAlphaFix) {
			Upscaling::GetSingleton()->CopyFrameGenerationBuffers();
		}

		frameGenerationFirstPersonAlphaFix = false;
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

/** @brief Capture the first-person alpha pass for FG guides and the Frame Warp exclusion mask. */
struct DrawWorld_FrameGenerationFirstPersonAlpha
{
	static void thunk(void* This)
	{
		auto upscaling = Upscaling::GetSingleton();
		upscaling->PreFrameGenerationAlpha();
		func(This);
		frameGenerationFirstPersonAlphaFix = upscaling->PostFrameGenerationAlpha();
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

/** @brief Hook for HBAO to fix dynamic resolution */
struct DrawWorld_Render_PreUI_NVHBAO
{
	static void thunk(struct DrawWorld* This)
	{
		FrameTiming::CpuScope cpu("World.HBAO");
		FrameTiming::Gpu11Scope gpu("World.HBAO");
		auto upscaling = Upscaling::GetSingleton();

		static auto renderTargetManager = Util::RenderTargetManager_GetSingleton();
		const bool requiresOverride = IsDynamicResolutionScaled();

		const auto ratios = GetDynamicResolutionRatios();
		originalDynamicHeightRatio = ratios.height;
		originalDynamicWidthRatio = ratios.width;

		if (requiresOverride) {
			upscaling->OverrideDepth(true);
			upscaling->OverrideRenderTargets({20});
			SetDynamicResolutionRatio(renderTargetManager, 1.0f, 1.0f);
		}

		func(This);

		if (requiresOverride) {
			upscaling->ResetDepth();
			upscaling->ResetRenderTargets({25});
			SetDynamicResolutionRatio(renderTargetManager, originalDynamicWidthRatio, originalDynamicHeightRatio);
		}
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

/** @brief Match deferred-composite targets and depth to the non-ENB DRS viewport. */
struct DrawWorld_DeferredComposite_RenderPassImmediately
{
	static void thunk(RE::BSRenderPass* This, uint a2, bool a3)
	{
		auto upscaling = Upscaling::GetSingleton();
		static auto renderTargetManager = Util::RenderTargetManager_GetSingleton();
		const bool requiresOverride = IsDynamicResolutionScaled();

		const auto ratios = GetDynamicResolutionRatios();
		originalDynamicHeightRatio = ratios.height;
		originalDynamicWidthRatio = ratios.width;
		if (requiresOverride) {
			upscaling->OverrideRenderTargets({20, 25, 57, 24, 23, 58, 59, 3, 9, 60, 61, 28});
			upscaling->OverrideDepth(true);
			SetDynamicResolutionRatio(renderTargetManager, 1.0f, 1.0f);
		}
		{
			FrameTiming::CpuScope cpu("World.DeferredComposite.Feature");
			FrameTiming::Gpu11Scope gpu("World.DeferredComposite.Feature");
			func(This, a2, a3);
		}

		if (requiresOverride) {
			upscaling->ResetRenderTargets({4});
			upscaling->ResetDepth();
			SetDynamicResolutionRatio(renderTargetManager, originalDynamicWidthRatio, originalDynamicHeightRatio);
		}
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

/** @brief Hook for BSImagespaceShaderLensFlare with depth override */
struct BSImagespaceShaderLensFlare_RenderLensFlare
{
	static void thunk(RE::NiCamera* a_camera)
	{
		auto upscaling = Upscaling::GetSingleton();

		const bool requiresOverride = IsDynamicResolutionScaled();

		if (requiresOverride)
			upscaling->OverrideDepth(true);

		func(a_camera);

		if (requiresOverride)
			upscaling->ResetDepth();
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

/** @brief Hook for BSImagespaceShaderSSLRRaytracing with replaced shader */
struct BSImagespaceShaderSSLRRaytracing_SetupTechnique_BeginTechnique
{
	static bool thunk(RE::BSShader* This, uint a2, uint a3, uint a4, uint a5)
	{
		const bool result = func(This, a2, a3, a4, a5);
		if (result && !ENBRenderDomain::Get().Active()) {
			Upscaling::GetSingleton()->PatchSSRShader();
		}
		return result;
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

/** @brief Hook for forward alpha rendering with opaque texture copy for reactive mask */
struct ForwardAlphaImpl_FinishAccumulating_Standard_PostResolveDepth
{
	static void thunk(RE::BSShaderAccumulator* This)
	{
		func(This);
		auto upscaling = Upscaling::GetSingleton();
		auto fidelityFX = FidelityFX::GetSingleton();

		if (upscaling->upscaleMethod == Upscaling::UpscaleMethod::kFSR)
			fidelityFX->CopyOpaqueTexture();
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

/** @brief Hook LoadingMenu to fix jitter scale */
struct LoadingMenu_Render_UpdateTemporalData
{
	static void thunk(RE::BSGraphics::State* This)
	{
		func(This);

		static auto renderTargetManager = Util::RenderTargetManager_GetSingleton();
		SetDynamicResolutionRatio(renderTargetManager, 1.0f, 1.0f);
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

/** @brief Hook to restore dynamic resolution settings */
struct DrawWorld_Imagespace
{
	static void thunk(struct DrawWorld* This)
	{
		FrameTiming::CpuScope cpu("World.ImageSpace");
		FrameTiming::Gpu11Scope gpu("World.ImageSpace");
		// Frozen backgrounds restore RT15 without Render_PreUI, so its
		// UpdateDynamicResolution hook does not run. Do not reuse gameplay's
		// temporal requests/jitter throughout a frozen menu.
		if (g_upscalingUpdateFrame != Util::State_GetSingleton()->frameCount) {
			Upscaling::GetSingleton()->UpdateUpscaling();
		}
		if (!EngineOwnsFrozenBackground()) {
			FrameTiming::CpuScope mask("World.ImageSpace.PipboyMask");
			PipboyTemporalMask::Capture();
		}
		{
			FrameTiming::CpuScope engine("World.ImageSpace.Engine");
			func(This);
		}

		static auto renderTargetManager = Util::RenderTargetManager_GetSingleton();

		SetDynamicResolutionRatio(renderTargetManager, originalDynamicWidthRatio, originalDynamicHeightRatio);
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

namespace
{
	using ENBOverlay_t = void (*)(void*);
	ENBOverlay_t g_nativeENBOverlay = nullptr;
	using TwWindowSize_t = int (*)(int, int);
	TwWindowSize_t g_nativeTwWindowSize = nullptr;
	uint32_t* g_enbOverlayDimensions = nullptr;

	void NativeENBOverlay(void* a_this)
	{
		FrameTiming::CpuScope cpu("ENB.Overlay");
		FrameTiming::Gpu11Scope gpu("ENB.Overlay");
		auto* swap = DX12SwapChain::GetSingleton();
		if (!ENBRenderDomain::Get().Active() || !swap->BeginNativeUI()) {
			g_nativeENBOverlay(a_this);
			return;
		}
		struct RestoreOverlayDimensions
		{
			uint32_t width = g_enbOverlayDimensions[0];
			uint32_t height = g_enbOverlayDimensions[1];
			~RestoreOverlayDimensions()
			{
				g_enbOverlayDimensions[0] = width;
				g_enbOverlayDimensions[1] = height;
			}
		} restore;
		g_enbOverlayDimensions[0] = swap->swapChainDesc.Width;
		g_enbOverlayDimensions[1] = swap->swapChainDesc.Height;
		// ENB's scene-only ResizeBuffers resets AntTweakBar dimensions without
		// recreating nativeUITexture. Track both lifetimes so GUI clipping and
		// input coordinates return to display size after each resize transaction.
		// TwWindowSize recreates font/GUI objects: never call it every Present.
		static uint64_t configuredGeneration = 0;
		static uint64_t configuredSceneResizeGeneration = 0;
		if ((configuredGeneration != swap->NativeUIGeneration() ||
			configuredSceneResizeGeneration != swap->ENBSceneResizeGeneration()) &&
			g_nativeTwWindowSize(static_cast<int>(swap->swapChainDesc.Width), static_cast<int>(swap->swapChainDesc.Height))) {
			configuredGeneration = swap->NativeUIGeneration();
			configuredSceneResizeGeneration = swap->ENBSceneResizeGeneration();
			logger::info("[ENB UI] Restored overlay coordinates {}x{}; native-generation={} scene-resize-generation={}",
				swap->swapChainDesc.Width, swap->swapChainDesc.Height, configuredGeneration, configuredSceneResizeGeneration);
		}
		g_nativeENBOverlay(a_this);
		// Only Present-time overlays see D; ENB effects/allocations still see R.
	}

	void InstallNativeENBOverlay()
	{
		const auto module = FindENBModule();
		if (!module || g_nativeENBOverlay) { return; }
		const auto base = reinterpret_cast<std::uintptr_t>(module);
		const auto create = reinterpret_cast<std::uintptr_t>(GetProcAddress(module, "D3D11CreateDeviceAndSwapChain"));
		struct Layout { std::uintptr_t create, overlay, dimensions; };
		constexpr Layout layouts[]{
			{ 0x2D220, 0x22E30, 0x1A6EA0 }, // ENB 0.501
			{ 0x275C0, 0x1D7E0, 0x15BD70 }, // ENB 0.496
			{ 0x20530, 0x17110, 0x14CA60 }  // ENB 0.420
		};
		constexpr std::array<std::uint8_t, 8> prefix{ 0x40, 0x55, 0x56, 0x57, 0x48, 0x83, 0xEC, 0x70 };
		for (const auto& layout : layouts) {
			if (create != base + layout.create ||
				std::memcmp(reinterpret_cast<void*>(base + layout.overlay), prefix.data(), prefix.size()) != 0) { continue; }
			g_nativeTwWindowSize = reinterpret_cast<TwWindowSize_t>(GetProcAddress(module, "TwWindowSize"));
			if (!g_nativeTwWindowSize) { break; }
			g_enbOverlayDimensions = reinterpret_cast<uint32_t*>(base + layout.dimensions);
			g_nativeENBOverlay = reinterpret_cast<ENBOverlay_t>(Detours::X64::DetourFunction(
				base + layout.overlay, reinterpret_cast<std::uintptr_t>(&NativeENBOverlay)));
			if (g_nativeENBOverlay) {
				logger::info("[ENB UI] Installed native overlay and AntTweakBar coordinate domain");
				return;
			}
		}
		logger::warn("[ENB UI] Unsupported overlay layout; ENB menu native coordinates unavailable");
	}
}
void Upscaling::InstallHooks()
{
	Screenshot::InstallHooks();
	// Disable TAA shader if using alternative scaling method
	stl::write_vfunc<0x8, ImageSpaceEffectTemporalAA_IsActive>(RE::VTABLE::ImageSpaceEffectTemporalAA[0]);
	stl::write_vfunc<0x1, ImageSpaceEffectTemporalAA_Render>(RE::VTABLE::ImageSpaceEffectTemporalAA[0]);
	// Fixed Fallout 4 entry points use explicit gateway prologues. These lengths
	// are instruction-boundary sizes verified in both OG 1.10.163 and AE 1.11.221.
	if (!REX::FModule::IsRuntimeNG()) {
		stl::detour_thunk_gateway<Interface3D_Renderer_SetViewport>(
			REL::ID{ 825410, 2222552 },
			5,
			"Interface3D::Renderer::SetViewport");
	}
	stl::detour_thunk_gateway<Interface3D_Renderer_Create>(
		REL::ID{ 88488, 2222519 },
		5,
		"Interface3D::Renderer::Create");

	const auto isOG = REX::FModule::IsRuntimeOG();
	const auto isNG = REX::FModule::IsRuntimeNG();
	if (!isNG) {
		// Measure the outer render phases and unmarked deferred-lighting work
		// on the same immediate context as the existing image-space scopes.
		const auto drawWorldAndUI = REL::ID{ 408683, 2228969 }.address();
		const auto preUI = REL::ID{ 984743, 2318321 }.address();
		ProfileRenderCall<kPreUIMarker>::Install(drawWorldAndUI + 0xDA, REL::ID{ 984743, 2318321 });
		ProfileRenderCall<kDeferredLightsMarker>::Install(preUI + (isOG ? 0x1BF : 0x39C), REL::ID{ 1108521, 2318312 });
		ProfileRenderCall<kDeferredCompositeMarker>::Install(preUI + (isOG ? 0x1C4 : 0x3A1), REL::ID{ 728427, 2318313 });
		ProfileRenderCall<kPostUIMarker>::Install(drawWorldAndUI + (isOG ? 0x196 : 0x1B6), REL::ID{ 1569210, 2318323 });
		// ENB injects DetailedShadow and SSAO inside these engine draw calls.
		const REL::ID renderPassImmediately{ 244233, 2318699 };
		const auto deferredLights = REL::ID{ 1108521, 2318312 }.address();
		const auto deferredComposite = REL::ID{ 728427, 2318313 }.address();
		ProfileRenderCall<kDeferredLightsPassMarker, bool, RE::BSRenderPass*, uint, bool>::Install(
			deferredLights + (isOG ? 0x159D : 0x1477), renderPassImmediately);
		ProfileRenderCall<kDeferredMainCompositeMarker, bool, RE::BSRenderPass*, uint, bool>::Install(
			deferredComposite + (isOG ? 0x1F4 : 0x1F5), renderPassImmediately);
	}
	if (isOG) {
		// These call sites are verified on 1.10.163. Keep the coarse markers on other runtimes.
		const auto prePass = REL::ID{ 56596, 0 }.address();
		ProfileRenderCall<kPrePassZMarker, void, RE::BSGraphics::Renderer*, RE::NiCamera*, RE::NiCamera*, float, float, float, float>::Install(
			prePass + 0x1E7, REL::ID{ 1491502, 0 });
		const REL::ID renderBatches{ 1048494, 0 };
		ProfileRenderCall<kPrePassFirstPersonMarker, void, RE::BSShaderAccumulator*, int, bool, int>::Install(prePass + 0x31B, renderBatches);
		ProfileRenderCall<kPrePassWorldBatchesMarker, void, RE::BSShaderAccumulator*, int, bool, int>::Install(prePass + 0x36A, renderBatches);
		const REL::ID renderGeometryGroup{ 1379976, 0 };
		ProfileRenderCall<kPrePassGeometry0Marker, void, RE::BSShaderAccumulator*, uint, bool>::Install(prePass + 0x395, renderGeometryGroup);
		ProfileRenderCall<kPrePassDistantObjectsMarker, void, void*>::Install(prePass + 0x3A2, REL::ID{ 148163, 0 });
		ProfileRenderCall<kPrePassGeometry1Marker, void, RE::BSShaderAccumulator*, uint, bool>::Install(prePass + 0x3B5, renderGeometryGroup);
	}
	// Normal simulation pacing before input/jobs, then the scene handoff.
	// The existing CALL5 helper retains each previous callee in func.
	// NG 1.10.984: Main::Run was inlined into the startup routine (id 2718225);
	// the standalone copy (id 2228908) is never called, and the live
	// `call Main::OnIdle` sits at +0xEB instead of AE's +0xCB.
	stl::write_thunk_call<Main_Run_OnIdle>(
		REL::ID{ 1125396, 2718225, 4484191 }.address() + (isOG ? 0xBB : isNG ? 0xEB : 0xCB));
	logger::info("[Reflex] Installed Main simulation hook; previous OnIdle={:x}", Main_Run_OnIdle::func.address());
	// OG and AE share the relocated loading Poll call shape. NG has no
	// validated Poll call site and retains the Renderer::Begin fallback.
	if (!isNG) {
		const auto loadingLoop = REL::ID{ 132841, 2227631 }.address();
		const auto pollCall = loadingLoop + (isOG ? 0x198 : 0x21E);
		// CALL5 remains chainable when another plugin already replaced the target.
		if (*reinterpret_cast<const std::uint8_t*>(pollCall) == 0xE8) {
			stl::write_thunk_call<Loading_PollInputDevices>(pollCall);
			logger::info("[Reflex] Installed loading pre-input hook; previous Poll={:x}", Loading_PollInputDevices::func.address());
		} else {
			logger::warn("[Reflex] Loading loop call-site validation failed; retaining Renderer::Begin fallback");
		}
	}

	stl::detour_thunk_gateway<Renderer_Begin_ENBDomains>(
		REL::ID{ 288964, 2276833 }, isOG ? 8 : 6, "Renderer::Begin frame pacing and ENB domains");

	stl::detour_thunk_gateway<UI_ScreenSpace_RenderMenus_Native>(
		REL::ID{ 230711, 2284762 }, 5, "UI::ScreenSpace_RenderMenus overlay composition");
	NativeInterfaceUI::InstallHooks(enbLoaded);
	if (enbLoaded) {
		InstallNativeENBOverlay();
		stl::detour_thunk_gateway<Scaleform_SetNativeScreenTarget>(
			REL::ID{ 1175949, 2284944 }, 6, "BSScaleformRenderer::SetCurrentRenderTarget native UI");
		// OG Begin +0x1F0 / AE Begin +0x1EC, immediately before per-frame
		// constants. Validate the call target before touching a runtime call site.
		const auto callSite = REL::ID{ 288964, 2276833 }.address() + (isOG ? 0x1F0 : 0x1EC);
		const auto* instruction = reinterpret_cast<const std::uint8_t*>(callSite);
		std::int32_t displacement = 0;
		std::memcpy(&displacement, instruction + 1, sizeof(displacement));
		const auto target = static_cast<std::uintptr_t>(static_cast<std::intptr_t>(callSite + 5) + displacement);
		if (instruction[0] == 0xE8 && target == REL::ID{ 1453219, 2721521 }.address()) {
			stl::write_thunk_call<Renderer_Begin_SetFrameBufferProperties>(callSite);
			logger::info("[ENB domain] Installed Renderer::Begin framebuffer metadata hook");
		} else {
			logger::error("[ENB domain] Renderer::Begin framebuffer call did not match; metadata hook NOT installed");
		}
	}

	// Control jitters, dynamic resolution, sampler states, and render targets
	stl::write_thunk_call<BSGraphics_State_UpdateDynamicResolution>(
		REL::ID{ 984743, 2318321 }.address() + (isOG ? 0x14B : 0x29F));

	// Add alternative scaling method
	stl::write_thunk_call<DrawWorld_Imagespace_SetUseDynamicResolutionViewportAsDefaultViewport>(
		REL::ID{ 587723, 2318322 }.address() + (isOG ? 0xE1 : 0xC5));

	// Control sampler states for mipmap bias
	stl::write_thunk_call<DrawWorld_Render_PreUI_DeferredPrePass>(
		REL::ID{ 984743, 2318321 }.address() + (isOG ? 0x17F : 0x2E3));
	stl::write_thunk_call<DrawWorld_Render_PreUI_Forward>(
		REL::ID{ 984743, 2318321 }.address() + (isOG ? 0x1C9 : 0x3A6));

	// Copy opaque texture for FSR reactive mask
	stl::write_thunk_call<ForwardAlphaImpl_FinishAccumulating_Standard_PostResolveDepth>(
		REL::ID{ 338205, 2318315 }.address() + (isOG ? 0x1DC : 0x4C6));

	// Capture first-person-alpha-safe motion vectors and depth for frame generation.
	stl::detour_thunk_gateway<DrawWorld_FrameGenerationForward>(
		REL::ID{ 656535, 2318315 },
		5,
		"DrawWorld::FrameGenerationForward");
	// ForwardAlphaImpl + 0x253 (OG) / +0x53D (AE) calls the first-person
	// accumulator's RenderAlphaGeometry; it is not a screen-space reticle draw.
	stl::write_thunk_call<DrawWorld_FrameGenerationFirstPersonAlpha>(
		REL::ID{ 338205, 2318315 }.address() + (isOG ? 0x253 : 0x53D));

	// This hook also owns native-AA evaluation and frame-generation input capture.
	stl::write_thunk_call<DrawWorld_Imagespace_LateRenderEffectRange>(
		REL::ID{ 587723, 2318322 }.address() + (isOG ? 0xD3 : 0xB7));

	// Fix dynamic resolution for BSDFComposite
	stl::write_thunk_call<DrawWorld_DeferredComposite_RenderPassImmediately>(
		REL::ID{ 728427, 2318313 }.address() + (isOG ? 0x8DC : 0x915));
	// Fix dynamic resolution for Lens Flare visibility
	stl::detour_thunk_gateway<BSImagespaceShaderLensFlare_RenderLensFlare>(
		REL::ID{ 676108, 2317547 },
		6,
		"BSImagespaceShaderLensFlare::RenderLensFlare");

	// Fix dynamic resolution for Screenspace Reflections
	stl::write_thunk_call<BSImagespaceShaderSSLRRaytracing_SetupTechnique_BeginTechnique>(
		REL::ID{ 779077, 2317302 }.address() + 0x1C);

	// Fix dynamic resolution for post processing
	stl::write_thunk_call<DrawWorld_Imagespace_RenderEffectRange>(
		REL::ID{ 587723, 2318322 }.address() + (isOG ? 0x9F : 0x83));

	// Bokeh's RT84/RT85 are logical transient targets backed by native-sized
	// pooled renderer slots. Match those physical allocations to the proxy
	// metadata while Bokeh runs so its normalized blur passes cannot scale the
	// active render rectangle a second time.
	stl::detour_thunk_gateway<BSGraphics_RenderTargetManager_AcquireRenderTarget_BokehProxy>(
		REL::ID{ 1468639, 2277219 },
		6,
		"BSGraphics::RenderTargetManager::AcquireRenderTarget");
	stl::detour_thunk_gateway<ImageSpaceEffectBokehDepthOfField_Render_BokehProxy>(
		REL::ID{ 1108909, 2318617 },
		5,
		"ImageSpaceEffectBokehDepthOfField::Dispatch");
	// Bokeh constants follow the proxy render size without touching shared State.
	// Size covers Bokeh::Render's body (OG 0x8BC, AE 0x889) for return-address filtering.
	g_bokehRenderBegin = REL::ID{ 1108909, 2318617 }.address();
	g_bokehRenderEnd = g_bokehRenderBegin + (isOG ? 0x8BC : 0x889);
	stl::detour_thunk_gateway<ImageSpaceShaderParam_SetPixelConstant_BokehProxy>(
		REL::ID{ 959652, 2317840 },
		isOG ? 6 : 11,
		"ImageSpaceShaderParam::SetPixelConstant");
	stl::detour_thunk_gateway<ImageSpaceShaderParam_SetVertexConstant_BokehProxy>(
		REL::ID{ 614318, 2317838 },
		isOG ? 6 : 11,
		"ImageSpaceShaderParam::SetVertexConstant");

	{
		// LooksMenu::ThrowPick +0x5C on OG and AE: call NiCamera::WindowPointToRay.
		const auto callSite = REL::ID{ 116364, 2223353 }.address() + 0x5C;
		const auto* instruction = reinterpret_cast<const std::uint8_t*>(callSite);
		std::int32_t displacement = 0;
		std::memcpy(&displacement, instruction + 1, sizeof(displacement));
		const auto target = static_cast<std::uintptr_t>(static_cast<std::intptr_t>(callSite + 5) + displacement);
		if (instruction[0] == 0xE8 && (!isOG || target == REL::ID{ 1351962 }.address())) {
			stl::write_thunk_call<LooksMenu_ThrowPick_WindowPointToRay>(callSite);
			logger::info("[LooksMenu] Installed face pick cursor clamp");
		} else {
			logger::error("[LooksMenu] ThrowPick WindowPointToRay call did not match; face pick clamp NOT installed");
		}
	}

	// Fix dynamic resolution for HBAO
	stl::write_thunk_call<DrawWorld_Render_PreUI_NVHBAO>(
		REL::ID{ 984743, 2318321 }.address() + (isOG ? 0x1BA : 0x397));

	// Fix VATs line thickness
	stl::write_thunk_call<ImageSpaceEffectVatsTarget_UpdateParams_SetPixelConstant>(
		REL::ID{ 1042583, 2317983 }.address() + (isOG ? 0xBB : 0x110));

	// Fix jitter in LoadingMenu
	stl::write_thunk_call<LoadingMenu_Render_UpdateTemporalData>(
		REL::ID{ 135719, 2249225 }.address() + (isOG ? 0x2BD : 0x275));

	// Fix dynamic resolution after upscaling
	stl::detour_thunk_gateway<DrawWorld_Imagespace>(
		REL::ID{ 587723, 2318322 },
		5,
		"DrawWorld::Imagespace");
	// ENB owns a full low-resolution frame from device creation onward. Do not
	// install private projection / DeferMix / prepass compensation hooks from
	// the old native-allocation bridge.
}

void Upscaling::InstallHighFPSPhysicsFixCompatibility()
{
	static bool installed = false;
	if (installed) {
		return;
	}

	const REL::ID servingThreadFunction{ 132841, 2227631 };
	if (REX::FModule::IsRuntimeOG()) {
		if (!HasHFPFDisableLoadingAnimationPatch(
				servingThreadFunction.address(),
				kHFPFDisableLoadingAnimationPatchOffsetOG,
				kHFPFDisableLoadingAnimationPatchOG)) {
			return;
		}

		stl::detour_thunk_gateway<JobListManager_ServingThread_DisplayLoadingScreen>(
			REL::ID{ 132841 },
			5,
			"JobListManager::ServingThread::DisplayLoadingScreen");
		installed = true;
		return;
	}

	if (InstallHFPFAELoadingLoopCompatibility(servingThreadFunction.address())) {
		logger::info(
			"[Upscaling] Installed High FPS Physics Fix loading-loop compatibility for AE");
		installed = true;
	}
}

struct SamplerStates
{
	ID3D11SamplerState* a[320];

	static SamplerStates* GetSingleton()
	{
		static auto samplerStates = reinterpret_cast<SamplerStates*>(REL::ID{ 44312, 2704455 }.address());
		return samplerStates;
	}
};

void Upscaling::LoadSettings()
{
	LoadSettings(SettingsLoad::Always);
}

void Upscaling::LoadSettings(SettingsLoad a_mode)
{
	std::scoped_lock lock(g_settingsLoadMutex);
	if (a_mode != SettingsLoad::Always && !SettingsFileChangedSinceLastLoad()) {
		return;
	}

	const bool hotReload = a_mode == SettingsLoad::HotReload;
	FILETIME writeTime{};
	if (hotReload && !TryGetSettingsWriteTime(writeTime)) {
		return;
	}

	CSimpleIniA ini;
	ini.SetUnicode();
	const auto readResult = ini.LoadFile(kSettingsPath);
	if (hotReload) {
		FILETIME currentWriteTime{};
		if (readResult < 0 || !TryGetSettingsWriteTime(currentWriteTime) ||
			CompareFileTime(&writeTime, &currentWriteTime) != 0) {
			return;
		}
		g_lastSettingsWriteTime = writeTime;
		g_lastSettingsFileExists = true;
		g_hasLastSettingsWriteTime = true;
	} else {
		RememberSettingsWriteTime();
	}
	g_settingsHotReload.store(ini.GetBoolValue("Testing", "bHotReloadSettings", false), std::memory_order_relaxed);
	FrameTiming::SetEnabled(ini.GetBoolValue("Testing", "bProfileFrameTiming", false),
		ini.GetBoolValue("Testing", "bProfilePresentCheckpoints", false));

	const auto previousUpscaleMethodPreference = static_cast<UpscaleMethod>(settings.upscaleMethodPreference);
	const auto previousQualityMode = settings.qualityMode;
	const auto previousFrameGenerationMode = settings.frameGenerationMode;
	const auto previousDLSSGGeneratedFrames = settings.dlssgGeneratedFrames;
	const auto previousDynamicMFGEnabled = settings.dynamicMFGEnabled;
	const auto previousDLSSModelPreset = settings.dlssModelPreset;
	const auto previousDLSSNRPosition = settings.dlssNRPosition;
	const auto previousDLSSNREnabled = settings.dlssNREnabled;
	const auto previousDLSSNRPassCount = settings.dlssNRPassCount;
	const auto previousNRSeparatePassSettings = settings.dlssNRSeparatePassSettings;
	const auto previousNRPassOptions = settings.dlssNRPassOptions;
	const auto previousDLSSNRPreset = settings.dlssNRPreset;
	const auto previousDLSSNRStyle = settings.dlssNRStyle;
	const auto previousDLSSNRUseAutoMask = settings.dlssNRUseAutoMask;
	const auto previousDLSSNRIntensity = settings.dlssNRIntensity;
	const auto previousDLSSNRLocalToneStrength = settings.dlssNRLocalToneStrength;
	const auto previousDLSSNRLocalStructureStrength = settings.dlssNRLocalStructureStrength;
	const auto previousDLSSNRSkinStructureStrength = settings.dlssNRSkinStructureStrength;

	settings.upscaleMethodPreference = static_cast<uint>(ini.GetLongValue("Settings", "iUpscaleMethodPreference", 2));
	settings.qualityMode = static_cast<uint>(ini.GetLongValue("Settings", "iQualityMode", 1));
	settings.frameGenerationMode = static_cast<uint>(ini.GetLongValue("Settings", "iFrameGenerationMode", 0));
	settings.frameGenerationProvider = static_cast<uint>(std::clamp<long>(ini.GetLongValue("Settings", "iFrameGenerationProvider", 0), 0, 2));
	settings.xessGeneratedFrames = static_cast<uint>(std::clamp<long>(ini.GetLongValue("Settings", "iXeSSGeneratedFrames", 0), 0, 6));
	settings.dlssgGeneratedFrames = static_cast<uint>(ini.GetLongValue("Settings", "iDLSSGGeneratedFrames", 0));
	settings.dynamicMFGEnabled = static_cast<uint>(ini.GetLongValue("Settings", "bDynamicMFGEnabled", 0));
	settings.dynamicMFGTargetFPS = static_cast<uint>(ini.GetLongValue("Settings", "iDynamicMFGTargetFPS", 300));
	const auto reflex = ini.GetLongValue("Settings", "iReflexMode", 1);
	settings.reflexMode = reflex >= 0 && reflex <= 4 ? static_cast<uint>(reflex) : 1u;
	settings.dlssModelPreset = static_cast<uint>(std::clamp<long>(ini.GetLongValue("Settings", "iDLSSModelPreset", 0), 0, 4));
	settings.dlssNREnabled = static_cast<uint>(ini.GetLongValue("DLSSNR", "bEnabled", 0) == 1);
	settings.dlssNRDisableInMenus = ini.GetBoolValue("DLSSNR", "bDisableInMenus", false) ? 1u : 0u;
	settings.dlssNRPosition = static_cast<uint>(std::clamp<long>(ini.GetLongValue("DLSSNR", "iPosition", 0), 0, 1));
	settings.dlssNRPassCount = static_cast<uint>(std::clamp<long>(ini.GetLongValue("DLSSNR", "iPassCount", 1), 1, 3));
	settings.vsyncMode = static_cast<uint>(std::clamp<long>(ini.GetLongValue("Presentation", "iVSyncMode", 0), 0, 2));
	const auto outputLimit = ini.GetLongValue("Presentation", "iOutputFPSLimit", 0);
	settings.outputFPSLimit = outputLimit <= 0 ? 0u : static_cast<uint>(std::clamp<long>(outputLimit, 10, 500));
	settings.dlssNRPreset = static_cast<uint>(std::clamp<long>(ini.GetLongValue("DLSSNR", "iPreset", 0), 0, 3));
	settings.dlssNRStyle = static_cast<uint>(std::clamp<long>(ini.GetLongValue("DLSSNR", "iStyle", 0), 0, 2));
	settings.dlssNRUseAutoMask = static_cast<uint>(ini.GetLongValue("DLSSNR", "bUseAutoMask", 0) == 1);
	settings.dlssNRIntensity = std::clamp(static_cast<float>(ini.GetDoubleValue("DLSSNR", "fIntensity", 1.0)), 0.0f, 1.0f);
	settings.dlssNRLocalToneStrength = std::clamp(static_cast<float>(ini.GetDoubleValue("DLSSNR", "fLocalToneStrength", 1.0)), 0.0f, 2.0f);
	settings.dlssNRLocalStructureStrength = std::clamp(static_cast<float>(ini.GetDoubleValue("DLSSNR", "fLocalStructureStrength", 1.0)), 0.0f, 2.0f);
	settings.dlssNRSkinStructureStrength = std::clamp(static_cast<float>(ini.GetDoubleValue("DLSSNR", "fSkinStructureStrength", 1.0)), -1.0f, 2.0f);
	settings.dlssNRSeparatePassSettings = ini.GetBoolValue("DLSSNR", "bSeparateSettingPerPass", false) ? 1u : 0u;
	for (size_t i = 0; i < settings.dlssNRPassOptions.size(); ++i) {
		const auto section = std::format("DLSSNR.Pass{}", i + 2);
		auto& pass = settings.dlssNRPassOptions[i];
		pass.performanceMode = nvngx::dlss_nr::kNativePerformanceMode;
		pass.preset = static_cast<uint>(std::clamp<long>(ini.GetLongValue(section.c_str(), "iPreset", settings.dlssNRPreset), 0, 3));
		pass.style = static_cast<uint>(std::clamp<long>(ini.GetLongValue(section.c_str(), "iStyle", settings.dlssNRStyle), 0, 2));
		pass.intensity = std::clamp(static_cast<float>(ini.GetDoubleValue(section.c_str(), "fIntensity", settings.dlssNRIntensity)), 0.0f, 1.0f);
		pass.localToneStrength = std::clamp(static_cast<float>(ini.GetDoubleValue(section.c_str(), "fLocalToneStrength", 0.0)), 0.0f, 2.0f);
		pass.localStructureStrength = std::clamp(static_cast<float>(ini.GetDoubleValue(section.c_str(), "fLocalStructureStrength", settings.dlssNRLocalStructureStrength)), 0.0f, 2.0f);
		pass.skinStructureStrength = std::clamp(static_cast<float>(ini.GetDoubleValue(section.c_str(), "fSkinStructureStrength", settings.dlssNRSkinStructureStrength)), -1.0f, 2.0f);
		pass.useAutoMask = ini.GetBoolValue(section.c_str(), "bUseAutoMask", settings.dlssNRUseAutoMask != 0);
	}
	settings.osdMode = static_cast<uint>(std::clamp<long>(ini.GetLongValue("Settings", "iOnScreenDisplay", 0), 0, 2));
	settings.extraVRAMBudgetMB = static_cast<uint>(std::clamp<long>(ini.GetLongValue("Misc", "iExtraVRAMBudgetMB", 0), 0, 2048));
	const auto legacySharpness = ini.GetDoubleValue("Settings", "fRCASSharpness", 0.2);
	settings.sharpness = std::clamp(static_cast<float>(ini.GetDoubleValue("Settings", "fSharpness", legacySharpness)), 0.0f, 1.0f);
	const auto previousDirectNGXSR = settings.directNGXSR;
	settings.directNGXSR = ini.GetBoolValue("Settings", "bDirectNGXSR", true) ? 1u : 0u;
	// Presenter wrapping is decided when a presenter is created.
	settings.streamlineWrapAllFG = ini.GetBoolValue("Settings", "bStreamlineWrapAllFG", false) ? 1u : 0u;
	settings.streamlineLogWarnings = ini.GetBoolValue("Settings", "bStreamlineLogWarnings", false) ? 1u : 0u;
	Streamline::SetLogWarnings(settings.streamlineLogWarnings != 0);
	if (!hotReload || previousDirectNGXSR != settings.directNGXSR) {
		logger::info("[Settings] bDirectNGXSR={} bStreamlineWrapAllFG={} bStreamlineLogWarnings={}",
			settings.directNGXSR, settings.streamlineWrapAllFG, settings.streamlineLogWarnings);
	}

	auto streamline = Streamline::GetSingleton();
	const auto currentUpscaleMethodPreference = static_cast<UpscaleMethod>(settings.upscaleMethodPreference);
	if (previousUpscaleMethodPreference != currentUpscaleMethodPreference || previousQualityMode != settings.qualityMode) {
		ClearFeatureRequestFailure(FeatureRequest::kDLSS);
		ClearFeatureRequestFailure(FeatureRequest::kFSR);
	}
	if (ENBRenderDomain::Get().Active() && previousQualityMode != settings.qualityMode) {
		logger::info("[ENB domain] Requested quality {}; active quality {} ({}x{}); scene-only resize queued, HWND/display unchanged",
			settings.qualityMode, ENBRenderDomain::Get().Quality(), ENBRenderDomain::Get().Width(), ENBRenderDomain::Get().Height());
	}
	if (previousUpscaleMethodPreference != currentUpscaleMethodPreference ||
		previousQualityMode != settings.qualityMode ||
		previousFrameGenerationMode != settings.frameGenerationMode ||
		previousDLSSGGeneratedFrames != settings.dlssgGeneratedFrames ||
		previousDynamicMFGEnabled != settings.dynamicMFGEnabled ||
		previousDLSSModelPreset != settings.dlssModelPreset ||
		previousDLSSNREnabled != settings.dlssNREnabled ||
		previousDLSSNRPosition != settings.dlssNRPosition ||
		previousDLSSNRPassCount != settings.dlssNRPassCount ||
		previousNRSeparatePassSettings != settings.dlssNRSeparatePassSettings ||
		(settings.dlssNRSeparatePassSettings && previousNRPassOptions != settings.dlssNRPassOptions) ||
		previousDLSSNRPreset != settings.dlssNRPreset ||
		previousDLSSNRStyle != settings.dlssNRStyle ||
		previousDLSSNRUseAutoMask != settings.dlssNRUseAutoMask ||
		previousDLSSNRIntensity != settings.dlssNRIntensity ||
		previousDLSSNRLocalToneStrength != settings.dlssNRLocalToneStrength ||
		previousDLSSNRLocalStructureStrength != settings.dlssNRLocalStructureStrength ||
		previousDLSSNRSkinStructureStrength != settings.dlssNRSkinStructureStrength) {
		DeferNRUntilPresent();
		streamline->RequestTemporalReset();
	}
	const auto switchedBetweenD3D12Upscalers =
		previousUpscaleMethodPreference != currentUpscaleMethodPreference &&
		previousUpscaleMethodPreference != UpscaleMethod::kDisabled;
	const auto switchedToD3D12Upscaler =
		previousUpscaleMethodPreference != currentUpscaleMethodPreference &&
		(IsSharedTemporalSR(currentUpscaleMethodPreference) || currentUpscaleMethodPreference == UpscaleMethod::kDLSS);

	if (switchedToD3D12Upscaler) {
		if (!DX12SwapChain::GetSingleton()->IsReady()) {
			logger::warn("[Upscaling] {} requires the D3D12 proxy swapchain. D3D11 SR upscaling is deprecated; native rendering will remain active.",
				magic_enum::enum_name(currentUpscaleMethodPreference));
		} else if (currentUpscaleMethodPreference == UpscaleMethod::kDLSS && !streamline->featureDLSS) {
			logger::warn("[Upscaling] DLSS was selected but Streamline DLSS is unavailable; FSR will remain active.");
		} else if (switchedBetweenD3D12Upscalers) {
			logger::info("[Upscaling] Runtime upscaler switch requested: {} -> {}",
				magic_enum::enum_name(previousUpscaleMethodPreference),
				magic_enum::enum_name(currentUpscaleMethodPreference));
		}
	}

	if (settings.frameGenerationMode > 0 && streamline->initialized && !streamline->UsesD3D12()) {
		logger::warn("[Upscaling] Frame generation unavailable: the D3D12 presenter did not initialize.");
	}
	if (hotReload) {
		logger::info("[Settings] Hot reloaded: SR={} quality={} FG mode={} requested provider={} active provider={} NR={}",
			settings.upscaleMethodPreference, settings.qualityMode, settings.frameGenerationMode,
			settings.frameGenerationProvider, GetFGProviderName(), settings.dlssNREnabled);
	}
}

bool Upscaling::SaveSettings(const Settings& a_settings)
{
	std::scoped_lock lock(g_settingsLoadMutex);
	const std::filesystem::path settingsPath(kSettingsPath);
	std::error_code directoryError;
	std::filesystem::create_directories(settingsPath.parent_path(), directoryError);
	if (directoryError) {
		logger::error("[Settings] Could not create settings directory: {}", directoryError.message());
		return false;
	}

	CSimpleIniA ini;
	ini.SetUnicode();
	ini.LoadFile(kSettingsPath);

	ini.SetLongValue("Settings", "iUpscaleMethodPreference", static_cast<long>(a_settings.upscaleMethodPreference));
	ini.SetLongValue("Settings", "iQualityMode", static_cast<long>(a_settings.qualityMode));
	ini.SetDoubleValue("Settings", "fSharpness", a_settings.sharpness);
	ini.SetLongValue("Settings", "iFrameGenerationMode", static_cast<long>(a_settings.frameGenerationMode));
	ini.SetLongValue("Settings", "iFrameGenerationProvider", static_cast<long>(std::min(a_settings.frameGenerationProvider, 2u)));
	ini.SetLongValue("Settings", "iXeSSGeneratedFrames", static_cast<long>(std::min(a_settings.xessGeneratedFrames, 6u)));
	ini.SetLongValue("Settings", "iDLSSGGeneratedFrames", static_cast<long>(a_settings.dlssgGeneratedFrames));
	ini.SetLongValue("Settings", "bDynamicMFGEnabled", static_cast<long>(a_settings.dynamicMFGEnabled));
	ini.SetLongValue("Settings", "iDynamicMFGTargetFPS", static_cast<long>(a_settings.dynamicMFGTargetFPS));
	ini.SetLongValue("Settings", "iReflexMode", static_cast<long>(a_settings.reflexMode));
	ini.SetLongValue("Settings", "iDLSSModelPreset", static_cast<long>(a_settings.dlssModelPreset));
	ini.SetLongValue("Settings", "iOnScreenDisplay", static_cast<long>(a_settings.osdMode));
	ini.SetLongValue("Misc", "iExtraVRAMBudgetMB", static_cast<long>(std::min(a_settings.extraVRAMBudgetMB, 2048u)));
	ini.Delete("Settings", "bENBGPUTiming");
	ini.Delete("Settings", "bImageSpaceEffectLog");
	ini.Delete("Settings", "bTaggedTextureDebug");

	ini.SetLongValue("DLSSNR", "iPosition", static_cast<long>(a_settings.dlssNRPosition));
	ini.SetLongValue("DLSSNR", "bEnabled", static_cast<long>(a_settings.dlssNREnabled));
	ini.SetBoolValue("DLSSNR", "bDisableInMenus", a_settings.dlssNRDisableInMenus != 0);
	ini.SetLongValue("DLSSNR", "iPassCount", static_cast<long>(std::clamp(a_settings.dlssNRPassCount, 1u, 3u)));
	ini.SetBoolValue("DLSSNR", "bSeparateSettingPerPass", a_settings.dlssNRSeparatePassSettings != 0);
	for (size_t i = 0; i < a_settings.dlssNRPassOptions.size(); ++i) {
		const auto section = std::format("DLSSNR.Pass{}", i + 2);
		const auto& pass = a_settings.dlssNRPassOptions[i];
		ini.SetLongValue(section.c_str(), "iPreset", pass.preset);
		ini.SetLongValue(section.c_str(), "iStyle", pass.style);
		ini.SetDoubleValue(section.c_str(), "fIntensity", pass.intensity);
		ini.SetDoubleValue(section.c_str(), "fLocalToneStrength", pass.localToneStrength);
		ini.SetDoubleValue(section.c_str(), "fLocalStructureStrength", pass.localStructureStrength);
		ini.SetDoubleValue(section.c_str(), "fSkinStructureStrength", pass.skinStructureStrength);
		ini.SetBoolValue(section.c_str(), "bUseAutoMask", pass.useAutoMask);
	}
	ini.SetLongValue("Presentation", "iVSyncMode", static_cast<long>(std::min(a_settings.vsyncMode, 2u)));
	ini.SetLongValue("Presentation", "iOutputFPSLimit", a_settings.outputFPSLimit == 0 ? 0L : static_cast<long>(std::clamp(a_settings.outputFPSLimit, 10u, 500u)));
	// NR always evaluates at 1:1 resolution, independently of SR quality.
	ini.Delete("DLSSNR", "iPerformanceMode");
	ini.SetLongValue("DLSSNR", "iPreset", static_cast<long>(a_settings.dlssNRPreset));
	ini.SetLongValue("DLSSNR", "iStyle", static_cast<long>(a_settings.dlssNRStyle));
	ini.SetDoubleValue("DLSSNR", "fIntensity", a_settings.dlssNRIntensity);
	ini.SetDoubleValue("DLSSNR", "fLocalToneStrength", a_settings.dlssNRLocalToneStrength);
	ini.SetDoubleValue("DLSSNR", "fLocalStructureStrength", a_settings.dlssNRLocalStructureStrength);
	ini.Delete("DLSSNR", "fGlobalToneStrength");
	ini.SetLongValue("DLSSNR", "bUseAutoMask", static_cast<long>(a_settings.dlssNRUseAutoMask));
	ini.SetDoubleValue("DLSSNR", "fSkinStructureStrength", a_settings.dlssNRSkinStructureStrength);

	const auto result = ini.SaveFile(kSettingsPath);
	if (result < 0) {
		logger::error("[Settings] Could not write {} (SimpleIni result {})", kSettingsPath, result);
		return false;
	}

	logger::info("[Settings] Saved settings from F4SE Menu Framework");
	return true;
}

void Upscaling::ReloadSettingsIfChanged()
{
	LoadSettings(SettingsLoad::IfChanged);
}

void Upscaling::PollSettingsHotReload()
{
	if (!g_settingsHotReload.load(std::memory_order_relaxed) ||
		DX12SwapChain::GetSingleton()->IsLoadingScreen() || UpscalingMenu::IsOpen()) {
		return;
	}

	static ULONGLONG nextPoll = 0;
	const auto now = GetTickCount64();
	if (now < nextPoll) {
		return;
	}
	nextPoll = now + 500;
	LoadSettings(SettingsLoad::HotReload);
}

void Upscaling::OnDataLoaded()
{
	RE::UI::GetSingleton()->RegisterSink<RE::MenuOpenCloseEvent>(this);
	LoadSettings();
	if (Streamline::GetSingleton()->frameWarpRuntime) FrameWarp::RegisterInput();
	ApplyTextureMemoryUpgradeReserve(true);
	UpdateGameSettings();
}

void Upscaling::UpdateTextureMemoryUpgradeReserve()
{
	ApplyTextureMemoryUpgradeReserve();
}

RE::BSEventNotifyControl Upscaling::ProcessEvent(const RE::MenuOpenCloseEvent& a_event, RE::BSTEventSource<RE::MenuOpenCloseEvent>*)
{
	auto singleton = GetSingleton();
	if (a_event.menuName == "LoadingMenu") {
		DX12SwapChain::GetSingleton()->NotifyLoadingScreen(a_event.opening);
	}

	// Preserve the existing pause-menu close path for settings written by
	// external tools or older MCM installations.
	if (a_event.menuName == "PauseMenu") {
		if (!a_event.opening) {
			singleton->ReloadSettingsIfChanged();
		}
	}

	return RE::BSEventNotifyControl::kContinue;
}

void Upscaling::UpdateRenderTarget(int index, float a_currentWidthRatio, float a_currentHeightRatio)
{
	// Get the game's renderer and save the original render target
	static auto rendererData = RE::BSGraphics::GetRendererData();
	originalRenderTargets[index] = rendererData->renderTargets[index];

	auto& originalRenderTarget = originalRenderTargets[index];
	auto& proxyRenderTarget = proxyRenderTargets[index];

	// Clean up existing proxy render target resources
	// We manually Release() these because they're game engine structures, not our smart pointers
	if (proxyRenderTarget.uaView)
		proxyRenderTarget.uaView->Release();
	proxyRenderTarget.uaView = nullptr;

	if (proxyRenderTarget.srView)
		proxyRenderTarget.srView->Release();
	proxyRenderTarget.srView = nullptr;

	if (proxyRenderTarget.rtView)
		proxyRenderTarget.rtView->Release();
	proxyRenderTarget.rtView = nullptr;

	if (proxyRenderTarget.texture)
		proxyRenderTarget.texture->Release();
	proxyRenderTarget.texture = nullptr;

	// Do not need to replace render targets at native resolution
	if (a_currentWidthRatio == 1.0f && a_currentHeightRatio == 1.0f)
		return;

	D3D11_TEXTURE2D_DESC textureDesc{};
	if (originalRenderTarget.texture)
		reinterpret_cast<ID3D11Texture2D*>(originalRenderTarget.texture)->GetDesc(&textureDesc);

	D3D11_RENDER_TARGET_VIEW_DESC rtViewDesc{};
	if (originalRenderTarget.rtView)
		reinterpret_cast<ID3D11RenderTargetView*>(originalRenderTarget.rtView)->GetDesc(&rtViewDesc);

	D3D11_SHADER_RESOURCE_VIEW_DESC srViewDesc{};
	if (originalRenderTarget.srView)
		reinterpret_cast<ID3D11ShaderResourceView*>(originalRenderTarget.srView)->GetDesc(&srViewDesc);

	D3D11_UNORDERED_ACCESS_VIEW_DESC uaViewDesc;
	if (originalRenderTarget.uaView)
		reinterpret_cast<ID3D11UnorderedAccessView*>(originalRenderTarget.uaView)->GetDesc(&uaViewDesc);

	// Scale texture dimensions (e.g., 1920x1080 @ 0.67 = 1280x720)
	textureDesc.Width = static_cast<uint>(static_cast<float>(textureDesc.Width) * a_currentWidthRatio);
	textureDesc.Height = static_cast<uint>(static_cast<float>(textureDesc.Height) * a_currentHeightRatio);

	auto device = reinterpret_cast<ID3D11Device*>(rendererData->device);

	if (originalRenderTarget.texture)
		DX::ThrowIfFailed(device->CreateTexture2D(&textureDesc, nullptr, reinterpret_cast<ID3D11Texture2D**>(&proxyRenderTarget.texture)));

	if (auto texture = reinterpret_cast<ID3D11Texture2D*>(proxyRenderTarget.texture)) {
		if (originalRenderTarget.rtView)
			DX::ThrowIfFailed(device->CreateRenderTargetView(texture, &rtViewDesc, reinterpret_cast<ID3D11RenderTargetView**>(&proxyRenderTarget.rtView)));

		if (originalRenderTarget.srView)
			DX::ThrowIfFailed(device->CreateShaderResourceView(texture, &srViewDesc, reinterpret_cast<ID3D11ShaderResourceView**>(&proxyRenderTarget.srView)));

		if (originalRenderTarget.uaView)
			DX::ThrowIfFailed(device->CreateUnorderedAccessView(texture, &uaViewDesc, reinterpret_cast<ID3D11UnorderedAccessView**>(&proxyRenderTarget.uaView)));
	}

#ifndef NDEBUG
	if (auto texture = reinterpret_cast<ID3D11Texture2D*>(proxyRenderTarget.texture)) {
		auto name = std::format("RT PROXY {}", index);
		texture->SetPrivateData(WKPDID_D3DDebugObjectName, static_cast<UINT>(name.size()), name.data());
	}

	if (auto rtView = reinterpret_cast<ID3D11RenderTargetView*>(proxyRenderTarget.rtView)) {
		auto name = std::format("RTV PROXY {}", index);
		rtView->SetPrivateData(WKPDID_D3DDebugObjectName, static_cast<UINT>(name.size()), name.data());
	}

	if (auto srView = reinterpret_cast<ID3D11ShaderResourceView*>(proxyRenderTarget.srView)) {
		auto name = std::format("SRV PROXY {}", index);
		srView->SetPrivateData(WKPDID_D3DDebugObjectName, static_cast<UINT>(name.size()), name.data());
	}

	if (auto uaView = reinterpret_cast<ID3D11UnorderedAccessView*>(proxyRenderTarget.uaView)) {
		auto name = std::format("UAV PROXY {}", index);
		uaView->SetPrivateData(WKPDID_D3DDebugObjectName, static_cast<UINT>(name.size()), name.data());
	}
#endif
}

void Upscaling::OverrideRenderTarget(int index, bool a_doCopy)
{
	if (!originalRenderTargets[index].texture || !proxyRenderTargets[index].texture)
		return;

	static auto rendererData = RE::BSGraphics::GetRendererData();

	// Replace the game's render target with our scaled proxy version
	rendererData->renderTargets[index] = proxyRenderTargets[index];

	// Optionally perform expensive copy operation
	if (a_doCopy) {
		// Get dimensions of both textures
		D3D11_TEXTURE2D_DESC srcDesc, dstDesc;
		reinterpret_cast<ID3D11Texture2D*>(originalRenderTargets[index].texture)->GetDesc(&srcDesc);
		reinterpret_cast<ID3D11Texture2D*>(proxyRenderTargets[index].texture)->GetDesc(&dstDesc);

		D3D11_BOX srcBox;
		srcBox.left = 0;
		srcBox.top = 0;
		srcBox.front = 0;
		srcBox.right = dstDesc.Width;
		srcBox.bottom = dstDesc.Height;
		srcBox.back = 1;

		auto context = reinterpret_cast<ID3D11DeviceContext*>(rendererData->context);
		context->CopySubresourceRegion(reinterpret_cast<ID3D11Texture2D*>(proxyRenderTargets[index].texture), 0, 0, 0, 0, reinterpret_cast<ID3D11Texture2D*>(originalRenderTargets[index].texture), 0, &srcBox);
	}
}

void Upscaling::ResetRenderTarget(int index, bool a_doCopy)
{
	if (!originalRenderTargets[index].texture || !proxyRenderTargets[index].texture)
		return;

	static auto rendererData = RE::BSGraphics::GetRendererData();

	// Optionally perform expensive copy operation before swapping back
	if (a_doCopy) {
		D3D11_TEXTURE2D_DESC srcDesc, dstDesc;
		reinterpret_cast<ID3D11Texture2D*>(proxyRenderTargets[index].texture)->GetDesc(&srcDesc);
		reinterpret_cast<ID3D11Texture2D*>(originalRenderTargets[index].texture)->GetDesc(&dstDesc);

		D3D11_BOX srcBox;
		srcBox.left = 0;
		srcBox.top = 0;
		srcBox.front = 0;
		srcBox.right = srcDesc.Width;
		srcBox.bottom = srcDesc.Height;
		srcBox.back = 1;

		auto context = reinterpret_cast<ID3D11DeviceContext*>(rendererData->context);
		context->CopySubresourceRegion(reinterpret_cast<ID3D11Texture2D*>(originalRenderTargets[index].texture), 0, 0, 0, 0, reinterpret_cast<ID3D11Texture2D*>(proxyRenderTargets[index].texture), 0, &srcBox);
	}

	// Restore the original render target
	rendererData->renderTargets[index] = originalRenderTargets[index];
}

void Upscaling::UpdateRenderTargets(float a_currentWidthRatio, float a_currentHeightRatio)
{
	if (ENBRenderDomain::Get().Active()) {
		// All game and ENB allocations already cover a full low-res frame.
		// No top-left subrect proxies, native promotion, or depth enlargement.
		auto* renderer = RE::BSGraphics::GetRendererData();
		if (auto* view = renderer->renderTargets[0].srView) {
			winrt::com_ptr<ID3D11Resource> resource;
			reinterpret_cast<ID3D11ShaderResourceView*>(view)->GetResource(resource.put());
			const auto texture = resource.try_as<ID3D11Texture2D>();
			if (!texture) {
				return;
			}
			D3D11_TEXTURE2D_DESC desc{};
			texture->GetDesc(&desc);
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_RENDER_TARGET;
			desc.MiscFlags = 0;
			EnsureTexture2D(desc, upscalingTexture, true, true, true);
		}
		return;
	}
	static auto previousWidthRatio = 0.0f;
	static auto previousHeightRatio = 0.0f;
	static bool previousNeedsUpscalingTexture = false;
	const bool needsUpscalingTexture = upscaleMethodNoMenu != UpscaleMethod::kDisabled;
	const bool suspendedAtNativeForMenu =
		a_currentWidthRatio == 1.0f &&
		a_currentHeightRatio == 1.0f &&
		upscaleMethod == UpscaleMethod::kDisabled &&
		needsUpscalingTexture;

	const bool nativeIdle =
		a_currentWidthRatio == 1.0f &&
		a_currentHeightRatio == 1.0f &&
		!needsUpscalingTexture &&
		!upscalingTexture &&
		!depthOverrideTexture &&
		!dilatedMotionVectorTexture;
	if (nativeIdle && !previousNeedsUpscalingTexture) {
		return;
	}

	if (suspendedAtNativeForMenu) {
		return;
	}

	// Check for resolution update
	if (previousWidthRatio == a_currentWidthRatio &&
		previousHeightRatio == a_currentHeightRatio &&
		previousNeedsUpscalingTexture == needsUpscalingTexture) {
		return;
	}

	previousWidthRatio = a_currentWidthRatio;
	previousHeightRatio = a_currentHeightRatio;
	previousNeedsUpscalingTexture = needsUpscalingTexture;
	Streamline::GetSingleton()->RequestTemporalReset();

	// Recreate render targets with new dimensions
	for (int i = 0; i < ARRAYSIZE(renderTargetsPatch); i++)
		UpdateRenderTarget(renderTargetsPatch[i], a_currentWidthRatio, a_currentHeightRatio);

	// Keep render-size dependent local textures allocated across menu
	// suspends. They are descriptor-checked below and in
	// EnsureDilatedMotionVectorResource(), so only real resolution/format changes
	// recreate GPU resources.
	for (std::size_t i = 0; i < dlssgInputsReady.size(); ++i) {
		dlssgInputsReady[i] = false;
		externalFrameGenerationInputsReady[i] = false;
		fsrD3D12InputsReady[i] = false;
		dlssD3D12InputsReady[i] = false;
		dlssD3D12Sharpened[i] = false;
		dlssD3D12TransparencyMaskReady[i] = false;
		dlssgInputFrameTokenIndices[i] = std::numeric_limits<uint32_t>::max();
		dlssgInputRenderSizes[i] = { 0.0f, 0.0f };
		dlssgInputDisplaySizes[i] = { 0.0f, 0.0f };
		externalFrameGenerationColorFormats[i] = DXGI_FORMAT_UNKNOWN;
		externalFrameGenerationFrameIDs[i] = 0;
		fsrInputJitters[i] = { 0.0f, 0.0f };
		fsrInputRenderSizes[i] = { 0.0f, 0.0f };
		fsrInputDisplaySizes[i] = { 0.0f, 0.0f };
	}

	// Match the final frame buffer texture. kMain is still a dynamic-resolution
	// scene target at this point in Fallout 4 and leaves the rest of the frame black.
	static auto rendererData = RE::BSGraphics::GetRendererData();
	auto frameBufferSRV = reinterpret_cast<ID3D11ShaderResourceView*>(rendererData->renderTargets[Util::ResolveRenderTarget(Util::RenderTarget::kFrameBuffer)].srView);

	ID3D11Resource* frameBufferResource;
	frameBufferSRV->GetResource(&frameBufferResource);

	D3D11_TEXTURE2D_DESC texDesc{};
	static_cast<ID3D11Texture2D*>(frameBufferResource)->GetDesc(&texDesc);

	frameBufferResource->Release();

	texDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_RENDER_TARGET;

	// Intermediate upscaling texture (stores DLSS/FSR output)
	EnsureTexture2D(texDesc, upscalingTexture, true, true, true);

	// Do not need to replace render targets at native resolution
	if (a_currentWidthRatio == 1.0f && a_currentHeightRatio == 1.0f)
		return;

	// Dynamic resolution depth texture (R32 float)
	texDesc.Width = static_cast<uint>(static_cast<float>(texDesc.Width) * a_currentWidthRatio);
	texDesc.Height = static_cast<uint>(static_cast<float>(texDesc.Height) * a_currentHeightRatio);

	texDesc.Format = DXGI_FORMAT_R32_FLOAT;
	EnsureTexture2D(texDesc, depthOverrideTexture, true, true);
}

std::pair<uint32_t, uint32_t> Upscaling::GetUnscaledRenderTargetSize(uint32_t a_index) const
{
	if (a_index >= 100) {
		return {};
	}
	const auto* renderTargetManager = Util::RenderTargetManager_GetSingleton();
	for (;;) {
		const auto generation = renderTargetDataGeneration.load();
		const auto& properties = (generation & 1) ? originalRenderTargetData[a_index] : renderTargetManager->renderTargetData[a_index];
		const std::pair<uint32_t, uint32_t> size{ properties.width, properties.height };
		std::atomic_thread_fence(std::memory_order_seq_cst);
		if (renderTargetDataGeneration.load() == generation) {
			return size;
		}
	}
}

void Upscaling::OverrideRenderTargets(std::initializer_list<int> a_indicesToCopy)
{
	// Replace all patched render targets with their scaled proxy versions
	for (int i = 0; i < ARRAYSIZE(renderTargetsPatch); i++) {
		int targetIndex = renderTargetsPatch[i];
		bool shouldCopy = std::find(a_indicesToCopy.begin(), a_indicesToCopy.end(), targetIndex) != a_indicesToCopy.end();
		OverrideRenderTarget(targetIndex, shouldCopy);
	}

	static auto renderTargetManager = Util::RenderTargetManager_GetSingleton();
	const auto ratios = GetDynamicResolutionRatios();

	for (int i = 0; i < 100; i++) {
		originalRenderTargetData[i] = renderTargetManager->renderTargetData[i];
	}
	++renderTargetDataGeneration;  // odd: the table is scaled
	for (int i = 0; i < 100; i++) {
		renderTargetManager->renderTargetData[i].width = static_cast<uint>(static_cast<float>(renderTargetManager->renderTargetData[i].width) * ratios.width);
		renderTargetManager->renderTargetData[i].height = static_cast<uint>(static_cast<float>(renderTargetManager->renderTargetData[i].height) * ratios.height);
	}

	// Check and override pixel shader SRVs that reference original render targets
	static auto rendererData = RE::BSGraphics::GetRendererData();
	auto context = reinterpret_cast<ID3D11DeviceContext*>(rendererData->context);

	// Get currently bound pixel shader SRVs (first 16 slots)
	ID3D11ShaderResourceView* boundSRVs[16] = {};
	context->PSGetShaderResources(0, 16, boundSRVs);

	// Scan through bound SRVs and replace any that match original render targets
	for (int srvSlot = 0; srvSlot < 16; srvSlot++) {
		if (!boundSRVs[srvSlot])
			continue;

		// Check if this SRV matches any original render target
		for (int rtIndex = 0; rtIndex < ARRAYSIZE(renderTargetsPatch); rtIndex++) {
			int targetIndex = renderTargetsPatch[rtIndex];
			auto& originalRT = originalRenderTargets[targetIndex];
			auto& proxyRT = proxyRenderTargets[targetIndex];

			// If the bound SRV matches an original render target SRV and we have a proxy
			if (boundSRVs[srvSlot] == reinterpret_cast<ID3D11ShaderResourceView*>(originalRT.srView) && proxyRT.srView) {
				// Replace with the proxy SRV
				auto proxySRV = reinterpret_cast<ID3D11ShaderResourceView*>(proxyRT.srView);
				context->PSSetShaderResources(srvSlot, 1, &proxySRV);
				break;
			}
		}

		// Release the reference from PSGetShaderResources
		boundSRVs[srvSlot]->Release();
	}

	// Temporarily disable dynamic resolution
	DrawWorld_Imagespace_SetUseDynamicResolutionViewportAsDefaultViewport::func(renderTargetManager, false);
}

void Upscaling::ResetRenderTargets(std::initializer_list<int> a_indicesToCopy)
{
	// Restore all original full-resolution render targets
	for (int i = 0; i < ARRAYSIZE(renderTargetsPatch); i++) {
		int targetIndex = renderTargetsPatch[i];
		// If indices array is empty, copy all. Otherwise, only copy if in the array
		bool shouldCopy = (a_indicesToCopy.size() == 0) ||
			std::find(a_indicesToCopy.begin(), a_indicesToCopy.end(), targetIndex) != a_indicesToCopy.end();
		ResetRenderTarget(targetIndex, shouldCopy);
	}

	static auto renderTargetManager = Util::RenderTargetManager_GetSingleton();

	// Restore original render target metadata (full-resolution dimensions)
	for (int i = 0; i < 100; i++) {
		renderTargetManager->renderTargetData[i] = originalRenderTargetData[i];
	}
	++renderTargetDataGeneration;  // even: the table is restored

	// Check and restore pixel shader SRVs that reference proxy render targets
	static auto rendererData = RE::BSGraphics::GetRendererData();
	auto context = reinterpret_cast<ID3D11DeviceContext*>(rendererData->context);

	// Get currently bound pixel shader SRVs (first 16 slots)
	ID3D11ShaderResourceView* boundSRVs[16] = {};
	context->PSGetShaderResources(0, 16, boundSRVs);

	// Scan through bound SRVs and replace any that match proxy render targets
	for (int srvSlot = 0; srvSlot < 16; srvSlot++) {
		if (!boundSRVs[srvSlot])
			continue;

		// Check if this SRV matches any proxy render target
		for (int rtIndex = 0; rtIndex < ARRAYSIZE(renderTargetsPatch); rtIndex++) {
			int targetIndex = renderTargetsPatch[rtIndex];
			auto& originalRT = originalRenderTargets[targetIndex];
			auto& proxyRT = proxyRenderTargets[targetIndex];

			// If the bound SRV matches a proxy render target SRV and we have an original
			if (boundSRVs[srvSlot] == reinterpret_cast<ID3D11ShaderResourceView*>(proxyRT.srView) && originalRT.srView) {
				// Replace with the original SRV
				auto originalSRV = reinterpret_cast<ID3D11ShaderResourceView*>(originalRT.srView);
				context->PSSetShaderResources(srvSlot, 1, &originalSRV);
				break;
			}
		}

		// Release the reference from PSGetShaderResources
		boundSRVs[srvSlot]->Release();
	}

	ID3D11RenderTargetView* boundRTVs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
	ID3D11DepthStencilView* boundDSV = nullptr;
	context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, boundRTVs, &boundDSV);

	ID3D11RenderTargetView* reboundRTVs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
	bool rebindOM = false;
	for (int slot = 0; slot < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++slot) {
		reboundRTVs[slot] = boundRTVs[slot];
		if (!boundRTVs[slot]) {
			continue;
		}

		for (int rtIndex = 0; rtIndex < ARRAYSIZE(renderTargetsPatch); ++rtIndex) {
			const int targetIndex = renderTargetsPatch[rtIndex];
			auto& originalRT = originalRenderTargets[targetIndex];
			auto& proxyRT = proxyRenderTargets[targetIndex];
			if (boundRTVs[slot] == reinterpret_cast<ID3D11RenderTargetView*>(proxyRT.rtView) && originalRT.rtView) {
				reboundRTVs[slot] = reinterpret_cast<ID3D11RenderTargetView*>(originalRT.rtView);
				rebindOM = true;
				break;
			}
		}
	}

	if (rebindOM) {
		context->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, reboundRTVs, boundDSV);
	}
	for (auto* rtv : boundRTVs) {
		if (rtv) {
			rtv->Release();
		}
	}
	if (boundDSV) {
		boundDSV->Release();
	}

	// Enable dynamic resolution again
	DrawWorld_Imagespace_SetUseDynamicResolutionViewportAsDefaultViewport::func(renderTargetManager, true);
}

void Upscaling::OverrideDepth(bool a_doCopy, bool a_refresh)
{
	static auto rendererData = RE::BSGraphics::GetRendererData();

	// Save the original depth SRV (with dynamic resolution)
	originalDepthView = reinterpret_cast<ID3D11ShaderResourceView*>(
		rendererData->depthStencilTargets[Util::ResolveDepthStencilTarget(Util::DepthStencilTarget::kMain)].srViewDepth);

	// Optionally perform expensive copy operation
	if (a_doCopy) {
		static auto gameViewport = Util::State_GetSingleton();

		// Copy depth once per frame, unless the caller needs geometry drawn since
		static auto previousFrame = gameViewport->frameCount;
		if (a_refresh || previousFrame != gameViewport->frameCount)
			CopyDepth();
		previousFrame = gameViewport->frameCount;
	}

	rendererData->depthStencilTargets[Util::ResolveDepthStencilTarget(Util::DepthStencilTarget::kMain)].srViewDepth =
		reinterpret_cast<REX::W32::ID3D11ShaderResourceView*>(depthOverrideTexture->srv.get());
}

void Upscaling::ResetDepth()
{
	static auto rendererData = RE::BSGraphics::GetRendererData();

	rendererData->depthStencilTargets[Util::ResolveDepthStencilTarget(Util::DepthStencilTarget::kMain)].srViewDepth =
		reinterpret_cast<REX::W32::ID3D11ShaderResourceView*>(originalDepthView);

}

void Upscaling::UpdateSamplerStates(float a_currentMipBias)
{
	static float previousMipBias = 1.0f;

	if (upscaleMethodNoMenu == UpscaleMethod::kDisabled) {
		previousMipBias = std::numeric_limits<float>::quiet_NaN();
		return;
	}

	static auto samplerStates = SamplerStates::GetSingleton();
	static auto rendererData = RE::BSGraphics::GetRendererData();
	auto device = reinterpret_cast<ID3D11Device*>(rendererData->device);

	// Check if mip bias has changed - only recreate sampler states if needed
	if (previousMipBias == a_currentMipBias)
		return;

	previousMipBias = a_currentMipBias;

	// Store original sampler states from the game. These are restored after the
	// scoped render passes that use the biased states.
	for (int a = 0; a < 320; a++)
		originalSamplerStates[a] = samplerStates->a[a];

	// Create new sampler states with negative LOD bias
	for (int a = 0; a < 320; a++) {
		// Release existing biased sampler state
		if (biasedSamplerStates[a]){
			biasedSamplerStates[a]->Release();
			biasedSamplerStates[a] = nullptr;
		}

		// Create modified version with LOD bias applied
		if (auto samplerState = originalSamplerStates[a]) {
			D3D11_SAMPLER_DESC samplerDesc;
			samplerState->GetDesc(&samplerDesc);

			// Only modify 16x anisotropic samplers (the high-quality ones)
			if (samplerDesc.Filter == D3D11_FILTER_ANISOTROPIC) {
				samplerDesc.MaxAnisotropy = 8; // Reduced from 16x to 8x for performance
				samplerDesc.MipLODBias = a_currentMipBias;
			}

			DX::ThrowIfFailed(device->CreateSamplerState(&samplerDesc, &biasedSamplerStates[a]));
		}
	}
}

void Upscaling::OverrideSamplerStates()
{
	if (upscaleMethod == UpscaleMethod::kDisabled ||
		(ENBRenderDomain::Get().Active() && (upscaleMethodNoMenu == UpscaleMethod::kDisabled || ShouldBlockUpscaling())))
		return;

	static auto samplerStates = SamplerStates::GetSingleton();
	for (int a = 0; a < 320; a++)
		samplerStates->a[a] = biasedSamplerStates[a];
}

void Upscaling::ResetSamplerStates()
{
	if (upscaleMethod == UpscaleMethod::kDisabled ||
		(ENBRenderDomain::Get().Active() && (upscaleMethodNoMenu == UpscaleMethod::kDisabled || ShouldBlockUpscaling())))
		return;

	static auto samplerStates = SamplerStates::GetSingleton();
	for (int a = 0; a < 320; a++)
		samplerStates->a[a] = originalSamplerStates[a];
}

void Upscaling::CopyDepth()
{
	static auto rendererData = RE::BSGraphics::GetRendererData();
	auto context = reinterpret_cast<ID3D11DeviceContext*>(rendererData->context);

	// Unbind all render targets before we start manipulating textures
	// This ensures we don't have any resource hazards during the copy
	context->OMSetRenderTargets(0, nullptr, nullptr);

	static auto gameViewport = Util::State_GetSingleton();

	// Calculate both display (screen) and render (scaled) resolutions
	auto screenSize = float2(float(gameViewport->screenWidth), float(gameViewport->screenHeight));
	const auto ratios = GetDynamicResolutionRatios();
	auto renderSize = float2(screenSize.x * ratios.width, screenSize.y * ratios.height);

	// Get the scaled depth buffer as input
	auto depthSRV = reinterpret_cast<ID3D11ShaderResourceView*>(rendererData->depthStencilTargets[Util::ResolveDepthStencilTarget(Util::DepthStencilTarget::kMain)].srViewDepth);

	// Get the dynamic resolution depth output UAV
	auto depthUAV = depthOverrideTexture->uav.get();

	// Also update the linearized depth used by other effects
	auto linearDepthUAV = reinterpret_cast<ID3D11UnorderedAccessView*>(rendererData->renderTargets[Util::ResolveRenderTarget(Util::RenderTarget::kMainDepthMips)].uaView);

	{
		UpdateAndBindUpscalingCB(context, screenSize, renderSize);

		{
			// Bind scaled depth as input (SRV)
			ID3D11ShaderResourceView* views[] = { depthSRV };
			context->CSSetShaderResources(0, ARRAYSIZE(views), views);

			// Bind full-resolution depth outputs (UAV)
			ID3D11UnorderedAccessView* uavs[] = { linearDepthUAV };
			context->CSSetUnorderedAccessViews(0, ARRAYSIZE(uavs), uavs, nullptr);

			// Run depth upscaling compute shader
			context->CSSetShader(GetOverrideLinearDepthCS(), nullptr, 0);

			// Dispatch with 8x8 thread groups covering the full screen resolution
			uint dispatchX = (uint)std::ceil(screenSize.x / 8.0f);
			uint dispatchY = (uint)std::ceil(screenSize.y / 8.0f);
			context->Dispatch(dispatchX, dispatchY, 1);
		}

		{
			// Bind scaled depth as input (SRV)
			ID3D11ShaderResourceView* views[] = { depthSRV };
			context->CSSetShaderResources(0, ARRAYSIZE(views), views);

			// Bind full-resolution depth outputs (UAV)
			ID3D11UnorderedAccessView* uavs[] = { depthUAV };
			context->CSSetUnorderedAccessViews(0, ARRAYSIZE(uavs), uavs, nullptr);

			// Run depth upscaling compute shader
			context->CSSetShader(GetOverrideDepthCS(), nullptr, 0);

			// Dispatch with 8x8 thread groups covering the render size
			uint dispatchX = (uint)std::ceil(renderSize.x / 8.0f);
			uint dispatchY = (uint)std::ceil(renderSize.y / 8.0f);
			context->Dispatch(dispatchX, dispatchY, 1);
		}

		// Clean up compute shader bindings to avoid resource hazards
		ID3D11ShaderResourceView* views[1] = { nullptr };
		context->CSSetShaderResources(0, ARRAYSIZE(views), views);

		ID3D11UnorderedAccessView* uavs[1] = { nullptr };
		context->CSSetUnorderedAccessViews(0, ARRAYSIZE(uavs), uavs, nullptr);

		ID3D11ComputeShader* shader = nullptr;
		context->CSSetShader(shader, nullptr, 0);
	}
}

bool Upscaling::WantsFrameGenerationInputs()
{
	return frameGenerationInputsWanted;
}

void Upscaling::RetireD3D11Texture(std::unique_ptr<Texture2D>& a_texture)
{
	if (!a_texture) {
		return;
	}

	deferredResourceReleases.push_back({ 0, std::move(a_texture), {}, 0,
		completedPresentCount + kDeferredResourceReleasePresents });
}

void Upscaling::RetireSharedD3D12Texture(
	std::unique_ptr<Texture2D>& a_texture,
	winrt::com_ptr<ID3D12Resource>& a_d3d12Resource,
	bool a_requiresPresentGrace)
{
	if (!a_texture && !a_d3d12Resource) {
		return;
	}

	deferredResourceReleases.push_back({
		0,
		std::move(a_texture),
		std::move(a_d3d12Resource),
		0,
		completedPresentCount + (a_requiresPresentGrace ? kDeferredResourceReleasePresents : 0) });
}

void Upscaling::RetireD3D12Resource(winrt::com_ptr<ID3D12Resource>& a_resource)
{
	if (!a_resource) {
		return;
	}

	deferredResourceReleases.push_back({ 0, {}, std::move(a_resource), 0,
		completedPresentCount + kDeferredResourceReleasePresents });
}

void Upscaling::AdvanceDeferredResourceReleases()
{
	++completedPresentCount;
	auto* swap = DX12SwapChain::GetSingleton();
	// Called after Present submission: retired objects may have been referenced
	// by commands recorded earlier in this frame, so do not stamp them at retire time.
	if (!deferredResourceReleases.empty() && deferredResourceReleases.back().d3d11Fence == 0) {
		uint64_t fence11 = 0, fence12 = 0;
		if (swap->GetRetirementFences(fence11, fence12)) {
			for (auto it = deferredResourceReleases.rbegin(); it != deferredResourceReleases.rend() && it->d3d11Fence == 0; ++it) {
				it->d3d11Fence = fence11;
				it->d3d12Fence = fence12;
			}
		}
	}
	// NR guides can become eligible before older SDK-tagged resources.
	// Do not let a 16-Present entry at the front pin those guides in VRAM.
	// Unstamped entries remain ineligible, even when their grace period is zero.
	for (auto it = deferredResourceReleases.begin(); it != deferredResourceReleases.end();) {
		if (it->d3d11Fence != 0 && it->releasePresent <= completedPresentCount &&
			swap->AreRetirementFencesComplete(it->d3d11Fence, it->d3d12Fence)) {
			it = deferredResourceReleases.erase(it);
		} else {
			++it;
		}
	}
}

void Upscaling::FlushDeferredResourceReleases()
{
	deferredResourceReleases.clear();
}

float2 Upscaling::GetFrameGenerationPatchSize(const D3D11_TEXTURE2D_DESC& color, const D3D11_TEXTURE2D_DESC& motion) const
{
	UINT width = std::min(color.Width, motion.Width);
	UINT height = std::min(color.Height, motion.Height);
	// Without ENB, the engine renders into the top-left of display-sized targets.
	// Match the integer render rectangle copied into the shared FG inputs.
	if (upscalingTexture && !ENBRenderDomain::Get().Active()) {
		const auto& display = upscalingTexture->desc;
		width = std::min(width, std::max(1u, static_cast<UINT>(display.Width * originalDynamicWidthRatio)));
		height = std::min(height, std::max(1u, static_cast<UINT>(display.Height * originalDynamicHeightRatio)));
	}
	return { static_cast<float>(width), static_cast<float>(height) };
}

bool Upscaling::EnsureFrameGenerationPatchResources(float2 a_renderSize, DXGI_FORMAT a_colorResourceFormat, DXGI_FORMAT a_colorSRVFormat, DXGI_FORMAT a_motionVectorFormat)
{
	const auto width = static_cast<UINT>(a_renderSize.x);
	const auto height = static_cast<UINT>(a_renderSize.y);
	if (width == 0 || height == 0 || a_colorResourceFormat == DXGI_FORMAT_UNKNOWN || a_colorSRVFormat == DXGI_FORMAT_UNKNOWN || a_motionVectorFormat == DXGI_FORMAT_UNKNOWN) {
		return false;
	}

	auto matches = [width, height](const std::unique_ptr<Texture2D>& a_texture, DXGI_FORMAT a_format) {
		if (!a_texture || !a_texture->resource) {
			return false;
		}

		D3D11_TEXTURE2D_DESC desc{};
		a_texture->resource->GetDesc(&desc);
		return desc.Width == width && desc.Height == height && desc.Format == a_format;
	};

	if (!matches(frameGenerationPreAlphaTexture, a_colorResourceFormat)) {
		RetireD3D11Texture(frameGenerationPreAlphaTexture);
		D3D11_TEXTURE2D_DESC desc{};
		desc.Width = width;
		desc.Height = height;
		desc.MipLevels = 1;
		desc.ArraySize = 1;
		desc.Format = a_colorResourceFormat;
		desc.SampleDesc.Count = 1;
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = a_colorSRVFormat;
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
		srvDesc.Texture2D.MipLevels = 1;

		try {
			auto snapshot = std::make_unique<Texture2D>(desc);
			snapshot->CreateSRV(srvDesc);
			frameGenerationPreAlphaTexture = std::move(snapshot);
		} catch (const std::exception& e) {
			if (!frameWarpAlphaUnavailable) logger::warn("[Upscaling] First-person snapshot unavailable: {}", e.what());
			frameWarpAlphaUnavailable = true;
			return false;
		}
		logger::debug("[FG] Pre-alpha snapshot allocated {}x{}", width, height);
	}

	// Frame Warp needs the color difference even when interpolation is off.
	if (!WantsFrameGenerationInputs()) return frameGenerationPreAlphaTexture->srv != nullptr;

	if (!matches(frameGenerationMotionVectorTexture, a_motionVectorFormat)) {
		RetireD3D11Texture(frameGenerationMotionVectorTexture);
		D3D11_TEXTURE2D_DESC desc{};
		desc.Width = width;
		desc.Height = height;
		desc.MipLevels = 1;
		desc.ArraySize = 1;
		desc.Format = a_motionVectorFormat;
		desc.SampleDesc.Count = 1;
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = desc.Format;
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
		srvDesc.Texture2D.MipLevels = 1;

		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
		uavDesc.Format = desc.Format;
		uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;

		frameGenerationMotionVectorTexture = std::make_unique<Texture2D>(desc);
		frameGenerationMotionVectorTexture->CreateSRV(srvDesc);
		frameGenerationMotionVectorTexture->CreateUAV(uavDesc);
	}

	if (!matches(frameGenerationDepthTexture, DXGI_FORMAT_R32_FLOAT)) {
		RetireD3D11Texture(frameGenerationDepthTexture);
		D3D11_TEXTURE2D_DESC desc{};
		desc.Width = width;
		desc.Height = height;
		desc.MipLevels = 1;
		desc.ArraySize = 1;
		desc.Format = DXGI_FORMAT_R32_FLOAT;
		desc.SampleDesc.Count = 1;
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = desc.Format;
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
		srvDesc.Texture2D.MipLevels = 1;

		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
		uavDesc.Format = desc.Format;
		uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;

		frameGenerationDepthTexture = std::make_unique<Texture2D>(desc);
		frameGenerationDepthTexture->CreateSRV(srvDesc);
		frameGenerationDepthTexture->CreateUAV(uavDesc);
	}

	return frameGenerationPreAlphaTexture &&
		frameGenerationMotionVectorTexture &&
		frameGenerationDepthTexture &&
		frameGenerationPreAlphaTexture->srv &&
		frameGenerationMotionVectorTexture->srv &&
		frameGenerationMotionVectorTexture->uav &&
		frameGenerationDepthTexture->srv &&
		frameGenerationDepthTexture->uav;
}

void Upscaling::CaptureDLSSAlpha(bool before)
try
{
	auto& s = dlssAlpha;
	const auto stamp = static_cast<uint64_t>(Util::State_GetSingleton()->frameCount) + 1;
	if (before) {
		s.preStamp = s.readyStamp = 0;
		if (!d3d12DLSSActive || s.unavailable) return;
		auto* player = RE::PlayerCharacter::GetSingleton();
		auto* camera = RE::PlayerCamera::GetSingleton();
		if (!player || (player->gunState != RE::GUN_STATE::kSighted && player->gunState != RE::GUN_STATE::kFireSighted) ||
			!camera || !camera->currentState ||
			(camera->currentState != camera->cameraStates[RE::CameraStates::kFirstPerson] &&
				camera->currentState != camera->cameraStates[RE::CameraStates::kIronSights])) return;
	} else if (s.preStamp != stamp) {
		return;
	}

	auto* renderer = RE::BSGraphics::GetRendererData();
	auto& color = renderer->renderTargets[Util::ResolveRenderTarget(Util::RenderTarget::kMainTemp)];
	if (!color.texture || !color.srView) return;
	auto* source = reinterpret_cast<ID3D11Texture2D*>(color.texture);
	D3D11_TEXTURE2D_DESC target{};
	source->GetDesc(&target);
	if (target.SampleDesc.Count != 1 || target.ArraySize != 1) return;
	const auto size = GetFrameGenerationPatchSize(target, target);
	const auto w = static_cast<UINT>(size.x);
	const auto h = static_cast<UINT>(size.y);
	// Keep both snapshots local to the central first-person overlay.
	const UINT side = std::min(w, h) / 8 * 2;
	if (!side) return;
	D3D11_SHADER_RESOURCE_VIEW_DESC view{};
	reinterpret_cast<ID3D11ShaderResourceView*>(color.srView)->GetDesc(&view);
	D3D11_TEXTURE2D_DESC tile{};
	tile.Width = tile.Height = side;
	tile.MipLevels = tile.ArraySize = tile.SampleDesc.Count = 1;
	tile.Format = view.Format;
	tile.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	if (s.width != w || s.height != h || !SharedTextureMatches(s.before, tile)) {
		s.historyStamp = 0;
		if (!before) return;
		s.width = w;
		s.height = h;
		EnsureTexture2D(tile, s.before, true, false);
		EnsureTexture2D(tile, s.after, true, false);
	}
	const UINT x = (w - side) / 2, y = (h - side) / 2;
	const D3D11_BOX region{ x, y, 0, x + side, y + side, 1 };
	auto* context = reinterpret_cast<ID3D11DeviceContext*>(renderer->context);
	context->CopySubresourceRegion((before ? s.before : s.after)->resource.get(), 0, 0, 0, 0, source, 0, &region);
	(before ? s.preStamp : s.readyStamp) = stamp;
}
catch (const std::exception& e) {
	dlssAlpha.unavailable = true;
	logger::warn("[DLSS] First-person snapshot unavailable: {}", e.what());
}

void Upscaling::PatchDLSSAlphaMotion(uint32_t slot)
try
{
	auto& s = dlssAlpha;
	const auto stamp = static_cast<uint64_t>(Util::State_GetSingleton()->frameCount) + 1;
	if (s.readyStamp != stamp || s.unavailable) return;
	s.readyStamp = 0;
	auto& mv = *dlssMotionVectorSharedTextures[slot];
	auto& depth = *dlssDepthSharedTextures[slot];
	if (mv.desc.Width != s.width || mv.desc.Height != s.height || mv.desc.Format != DXGI_FORMAT_R16G16_FLOAT) return;
	FrameTiming::Gpu11Scope gpu("Upscaling.DLSSAlphaMotion");
	if (!s.shader) {
		s.shader.attach(static_cast<ID3D11ComputeShader*>(Util::CompileShader(
			L"Data/F4SE/Plugins/FrameGeneration/GenerateSharedBuffersCS.hlsl", {}, "cs_5_0", "DLSSMotion")));
		if (!s.shader) {
			logger::warn("[DLSS] First-person motion shader unavailable, keeping engine motion");
			s.unavailable = true;
			return;
		}
		s.constants = std::make_unique<ConstantBuffer>(ConstantBufferDesc<float4>(true));
	}
	auto tile = s.before->desc;
	tile.Format = DXGI_FORMAT_R8_UNORM;
	tile.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
	EnsureTexture2D(tile, s.current, true, true);
	tile.Format = mv.desc.Format;
	tile.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
	EnsureTexture2D(tile, s.motion, false, true);
	EnsureTextureSRV(mv);
	EnsureTextureSRV(depth);
	auto* context = reinterpret_cast<ID3D11DeviceContext*>(RE::BSGraphics::GetRendererData()->context);
	const bool consecutive = s.historyStamp && s.historyStamp + 1 == stamp;
	// DLSS's raster sample offset is -jitter. Map this sample to the previous grid.
	s.constants->Update(float4{ jitter.x - s.previousJitter.x, jitter.y - s.previousJitter.y, consecutive ? 1.0f : 0.0f, 0.0f });
	ID3D11Buffer* cb = s.constants->CB();
	ID3D11ShaderResourceView* views[]{ s.before->srv.get(), s.after->srv.get(), mv.srv.get(), depth.srv.get(),
		consecutive ? s.previous->srv.get() : nullptr };
	ID3D11UnorderedAccessView* outputs[]{ s.motion->uav.get(), nullptr, s.current->uav.get() };
	context->CSSetConstantBuffers(0, 1, &cb);
	context->CSSetShaderResources(0, ARRAYSIZE(views), views);
	context->CSSetUnorderedAccessViews(0, ARRAYSIZE(outputs), outputs, nullptr);
	context->CSSetShader(s.shader.get(), nullptr, 0);
	context->Dispatch((tile.Width + 7) / 8, (tile.Height + 7) / 8, 1);
	std::fill_n(views, ARRAYSIZE(views), nullptr);
	std::fill_n(outputs, ARRAYSIZE(outputs), nullptr);
	context->CSSetShaderResources(0, ARRAYSIZE(views), views);
	context->CSSetUnorderedAccessViews(0, ARRAYSIZE(outputs), outputs, nullptr);
	cb = nullptr;
	context->CSSetConstantBuffers(0, 1, &cb);
	context->CSSetShader(nullptr, nullptr, 0);
	if (consecutive) {
		context->CopySubresourceRegion(mv.resource.get(), 0, (s.width - tile.Width) / 2, (s.height - tile.Height) / 2, 0,
			s.motion->resource.get(), 0, nullptr);
	}
	std::swap(s.previous, s.current);
	s.previousJitter = jitter;
	s.historyStamp = stamp;
}
catch (const std::exception& e) {
	dlssAlpha.unavailable = true;
	logger::warn("[DLSS] Keeping original first-person motion: {}", e.what());
}

void Upscaling::PreFrameGenerationAlpha()
{
	CaptureDLSSAlpha(true);
	static auto gameViewport = Util::State_GetSingleton();
	frameGenerationBuffersReady = false;
	frameGenerationPreAlphaReady = false;
	auto* swap = DX12SwapChain::GetSingleton();
	preAlphaWarpSlot = !frameWarpAlphaUnavailable && swap->FrameWarpActive() ? swap->GetFrameIndex() : kDX12FrameCount;
	const bool guides = WantsFrameGenerationInputs();
	if (preAlphaWarpSlot < frameWarpAlpha.size()) frameWarpAlpha[preAlphaWarpSlot].stamp = 0;
	else if (!guides) return;
	FrameTiming::CpuScope cpu("FG.PreAlphaSnapshot");
	FrameTiming::Gpu11Scope gpu("FG.PreAlphaSnapshot");

	static auto rendererData = RE::BSGraphics::GetRendererData();
	auto context = reinterpret_cast<ID3D11DeviceContext*>(rendererData->context);
	auto& colorPostAlpha = rendererData->renderTargets[Util::ResolveRenderTarget(Util::RenderTarget::kMainTemp)];
	auto& motionVector = rendererData->renderTargets[Util::ResolveRenderTarget(Util::RenderTarget::kMotionVectors)];
	if (!colorPostAlpha.texture || !colorPostAlpha.srView || (guides && !motionVector.texture)) {
		return;
	}

	D3D11_TEXTURE2D_DESC colorDesc{};
	reinterpret_cast<ID3D11Texture2D*>(colorPostAlpha.texture)->GetDesc(&colorDesc);
	D3D11_SHADER_RESOURCE_VIEW_DESC colorSRVDesc{};
	reinterpret_cast<ID3D11ShaderResourceView*>(colorPostAlpha.srView)->GetDesc(&colorSRVDesc);
	auto motionVectorDesc = colorDesc;
	if (guides) reinterpret_cast<ID3D11Texture2D*>(motionVector.texture)->GetDesc(&motionVectorDesc);

	const auto renderSize = GetFrameGenerationPatchSize(colorDesc, motionVectorDesc);
	if (!EnsureFrameGenerationPatchResources(renderSize, colorDesc.Format, colorSRVDesc.Format, motionVectorDesc.Format)) {
		return;
	}

	// The first-person projection uses the backing target. DLSS already compensates
	// for the render subrect, so its sample offset is in render pixels.
	if (preAlphaWarpSlot < frameWarpAlpha.size()) {
		frameWarpAlpha[preAlphaWarpSlot].sampleOffset = upscaleMethod == UpscaleMethod::kDLSS ?
			float2{ -jitter.x, -jitter.y } :
			float2{ -jitter.x * colorDesc.Width / renderSize.x, -jitter.y * colorDesc.Height / renderSize.y };
	}
	const D3D11_BOX sourceBox{ 0, 0, 0, static_cast<UINT>(renderSize.x), static_cast<UINT>(renderSize.y), 1 };
	context->CopySubresourceRegion(
		frameGenerationPreAlphaTexture->resource.get(),
		0,
		0,
		0,
		0,
		reinterpret_cast<ID3D11Texture2D*>(colorPostAlpha.texture),
		0,
		&sourceBox);
	frameGenerationPreAlphaFrame = gameViewport->frameCount;
	frameGenerationPreAlphaReady = true;
}

FrameWarp::AlphaMask Upscaling::GetFrameWarpAlpha(uint32_t slot, uint32_t frame) const
{
	const auto& alpha = frameWarpAlpha[slot];
	if (alpha.stamp != static_cast<uint64_t>(frame) + 1) return {};
	return { alpha.shared.get(), alpha.sampleOffset };
}

bool Upscaling::PostFrameGenerationAlpha()
{
	CaptureDLSSAlpha(false);
	static auto gameViewport = Util::State_GetSingleton();
	if (!frameGenerationPreAlphaTexture ||
		!frameGenerationPreAlphaReady ||
		frameGenerationPreAlphaFrame != gameViewport->frameCount) {
		return false;
	}

	static auto rendererData = RE::BSGraphics::GetRendererData();
	FrameTiming::CpuScope cpu("FG.PatchAlphaGuides");
	FrameTiming::Gpu11Scope gpu("FG.PatchAlphaGuides");
	auto context = reinterpret_cast<ID3D11DeviceContext*>(rendererData->context);
	auto& colorPostAlpha = rendererData->renderTargets[Util::ResolveRenderTarget(Util::RenderTarget::kMainTemp)];
	auto& motionVector = rendererData->renderTargets[Util::ResolveRenderTarget(Util::RenderTarget::kMotionVectors)];
	auto& depth = rendererData->depthStencilTargets[Util::ResolveDepthStencilTarget(Util::DepthStencilTarget::kMain)];

	if (!colorPostAlpha.srView) {
		return false;
	}

	const bool guides = WantsFrameGenerationInputs() && motionVector.srView && depth.srViewDepth &&
		frameGenerationMotionVectorTexture && frameGenerationDepthTexture;
	const auto& desc = frameGenerationPreAlphaTexture->desc;
	auto* swap = DX12SwapChain::GetSingleton();
	const auto slot = swap->GetFrameIndex();
	auto& alpha = frameWarpAlpha[slot];
	ID3D11ComputeShader* shader = nullptr;
	if (preAlphaWarpSlot == slot && swap->WaitForFrameSlot(slot, true)) {
		// Publish directly into this slot. Its existing input fence covers both
		// the D3D11 dispatch and the D3D12 read, with no extra copy or flush.
		try {
			auto maskDesc = desc;
			maskDesc.Format = DXGI_FORMAT_R8_UNORM;
			maskDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
			EnsureSharedD3D12Texture(this, maskDesc, alpha.texture, alpha.shared, true);
			shader = GetGenerateFrameGenerationBuffersCS(guides, true);
		} catch (const std::exception& e) {
			logger::warn("[Reflex 2] First-person alpha mask unavailable: {}", e.what());
		}
		frameWarpAlphaUnavailable = !shader;
	}
	const bool warp = shader != nullptr;
	if (!warp && guides) shader = GetGenerateFrameGenerationBuffersCS(true, false);
	if (!shader) return false;

	context->OMSetRenderTargets(0, nullptr, nullptr);
	ID3D11ShaderResourceView* views[] = {
		frameGenerationPreAlphaTexture->srv.get(),
		reinterpret_cast<ID3D11ShaderResourceView*>(colorPostAlpha.srView),
		reinterpret_cast<ID3D11ShaderResourceView*>(motionVector.srView),
		reinterpret_cast<ID3D11ShaderResourceView*>(depth.srViewDepth)
	};
	ID3D11UnorderedAccessView* uavs[] = {
		guides ? frameGenerationMotionVectorTexture->uav.get() : nullptr,
		guides ? frameGenerationDepthTexture->uav.get() : nullptr,
		warp ? alpha.texture->uav.get() : nullptr
	};
	const UINT srvCount = guides ? 4 : 2;
	const UINT uavCount = warp ? 3 : 2;
	context->CSSetShaderResources(0, srvCount, views);
	context->CSSetUnorderedAccessViews(0, uavCount, uavs, nullptr);
	context->CSSetShader(shader, nullptr, 0);
	context->Dispatch((desc.Width + 7) / 8, (desc.Height + 7) / 8, 1);

	ID3D11ShaderResourceView* nullViews[4]{};
	ID3D11UnorderedAccessView* nullUavs[3]{};
	context->CSSetShaderResources(0, srvCount, nullViews);
	context->CSSetUnorderedAccessViews(0, uavCount, nullUavs, nullptr);
	context->CSSetShader(nullptr, nullptr, 0);
	if (warp) alpha.stamp = static_cast<uint64_t>(gameViewport->frameCount) + 1;
	if (guides) {
		frameGenerationBuffersFrame = gameViewport->frameCount;
		frameGenerationBuffersReady = true;
	}
	return guides;
}

void Upscaling::CopyFrameGenerationBuffers()
{
	frameGenerationBuffersReady = false;
	frameGenerationPreAlphaReady = false;
	if (!WantsFrameGenerationInputs()) {
		return;
	}
	FrameTiming::CpuScope cpu("FG.CopyForwardGuides");
	FrameTiming::Gpu11Scope gpu("FG.CopyForwardGuides");

	static auto rendererData = RE::BSGraphics::GetRendererData();
	auto context = reinterpret_cast<ID3D11DeviceContext*>(rendererData->context);
	auto& colorPostAlpha = rendererData->renderTargets[Util::ResolveRenderTarget(Util::RenderTarget::kMainTemp)];
	auto& motionVector = rendererData->renderTargets[Util::ResolveRenderTarget(Util::RenderTarget::kMotionVectors)];
	auto& depth = rendererData->depthStencilTargets[Util::ResolveDepthStencilTarget(Util::DepthStencilTarget::kMain)];
	if (!colorPostAlpha.texture || !colorPostAlpha.srView || !motionVector.texture || !motionVector.srView || !depth.srViewDepth) {
		return;
	}

	D3D11_TEXTURE2D_DESC colorDesc{};
	reinterpret_cast<ID3D11Texture2D*>(colorPostAlpha.texture)->GetDesc(&colorDesc);
	D3D11_SHADER_RESOURCE_VIEW_DESC colorSRVDesc{};
	reinterpret_cast<ID3D11ShaderResourceView*>(colorPostAlpha.srView)->GetDesc(&colorSRVDesc);
	D3D11_TEXTURE2D_DESC motionVectorDesc{};
	reinterpret_cast<ID3D11Texture2D*>(motionVector.texture)->GetDesc(&motionVectorDesc);

	const auto renderSize = GetFrameGenerationPatchSize(colorDesc, motionVectorDesc);
	if (!EnsureFrameGenerationPatchResources(renderSize, colorDesc.Format, colorSRVDesc.Format, motionVectorDesc.Format)) {
		return;
	}

	context->OMSetRenderTargets(0, nullptr, nullptr);
	const D3D11_BOX sourceBox{ 0, 0, 0, static_cast<UINT>(renderSize.x), static_cast<UINT>(renderSize.y), 1 };
	context->CopySubresourceRegion(
		frameGenerationMotionVectorTexture->resource.get(),
		0,
		0,
		0,
		0,
		reinterpret_cast<ID3D11Texture2D*>(motionVector.texture),
		0,
		&sourceBox);

	auto shader = GetCopyDepthToFrameGenerationCS();
	if (!shader) {
		return;
	}

	ID3D11ShaderResourceView* views[] = { reinterpret_cast<ID3D11ShaderResourceView*>(depth.srViewDepth) };
	context->CSSetShaderResources(0, ARRAYSIZE(views), views);
	ID3D11UnorderedAccessView* uavs[] = { frameGenerationDepthTexture->uav.get() };
	context->CSSetUnorderedAccessViews(0, ARRAYSIZE(uavs), uavs, nullptr);
	context->CSSetShader(shader, nullptr, 0);
	context->Dispatch(static_cast<UINT>(std::ceil(renderSize.x / 8.0f)), static_cast<UINT>(std::ceil(renderSize.y / 8.0f)), 1);

	ID3D11ShaderResourceView* nullViews[1] = {};
	context->CSSetShaderResources(0, ARRAYSIZE(nullViews), nullViews);
	ID3D11UnorderedAccessView* nullUavs[1] = {};
	context->CSSetUnorderedAccessViews(0, ARRAYSIZE(nullUavs), nullUavs, nullptr);
	ID3D11ComputeShader* nullShader = nullptr;
	context->CSSetShader(nullShader, nullptr, 0);

	static auto gameViewport = Util::State_GetSingleton();
	frameGenerationBuffersFrame = gameViewport->frameCount;
	frameGenerationBuffersReady = true;
}

bool Upscaling::IsFrameGenerationActive() const
{
	return frameGenerationActive && !DX12SwapChain::GetSingleton()->IsLoadingRecoveryPending();
}

bool Upscaling::IsExternalFrameGenerationActive() const
{
	return externalFrameGenerationActive && !DX12SwapChain::GetSingleton()->IsLoadingRecoveryPending();
}

bool Upscaling::ShouldBlockTemporalFeatures() const
{
	const auto* dx12SwapChain = DX12SwapChain::GetSingleton();
	if (dx12SwapChain->IsReady() &&
		(dx12SwapChain->IsWindowUnavailable() || dx12SwapChain->AreTemporalFeaturesSuspended())) {
		return true;
	}

	if (const auto ui = RE::UI::GetSingleton()) {
		if (ui->menuMode > 0 || ui->freezeFramePause > 0) {
			return true;
		}
	}

	return false;
}

void Upscaling::OnD3D12TemporalSuspend()
{
	for (std::size_t i = 0; i < dlssgInputsReady.size(); ++i) {
		dlssgInputsReady[i] = false;
		externalFrameGenerationInputsReady[i] = false;
		fsrD3D12InputsReady[i] = false;
		dlssD3D12InputsReady[i] = false;
		dlssD3D12Sharpened[i] = false;
		dlssD3D12TransparencyMaskReady[i] = false;
		RetireD3D12Resource(dlssD3D12PresentFinal[i]);
		dlssgInputFrameTokenIndices[i] = std::numeric_limits<uint32_t>::max();
		dlssgInputRenderSizes[i] = { 0.0f, 0.0f };
		dlssgInputDisplaySizes[i] = { 0.0f, 0.0f };
	}
	frameGenerationBuffersReady = false;
	frameGenerationActive = false;
	externalFrameGenerationActive = false;
	frameGenerationInputsWanted = false;
	d3d12DLSSActive = false;
	Streamline::GetSingleton()->RequestTemporalReset();
}

bool Upscaling::ShouldBlockUpscaling() const
{
	const auto* dx12SwapChain = DX12SwapChain::GetSingleton();
	if (dx12SwapChain->IsReady() &&
		(dx12SwapChain->IsWindowUnavailable() || dx12SwapChain->AreTemporalFeaturesSuspended())) {
		return true;
	}

	// Custom-rendering menus must stay in the native game composition path. All
	// other temporal-block conditions keep SR/NR active and only suppress FG.
	if (IsCustomRenderingMenuOpen()) {
		return true;
	}

	return false;
}

bool Upscaling::ShouldBlockFrameGeneration() const
{
	return IsCustomRenderingMenuOpen() || ShouldBlockTemporalFeatures() || !dlssgMenuResumeReady;
}

Upscaling::UpscaleMethod Upscaling::GetUpscaleMethod(bool a_checkMenu)
{
	auto streamline = Streamline::GetSingleton();

	if (a_checkMenu && ShouldBlockUpscaling()) {
		return UpscaleMethod::kDisabled;
	}

	UpscaleMethod currentUpscaleMethod = (UpscaleMethod)settings.upscaleMethodPreference;
	const bool dx12Ready = DX12SwapChain::GetSingleton()->CanEvaluateD3D12();
	if ((currentUpscaleMethod == UpscaleMethod::kDLSS || IsSharedTemporalSR(currentUpscaleMethod)) && !dx12Ready) {
		return UpscaleMethod::kDisabled;
	}
		
	// If DLSS is not available, default to FSR
	if (!streamline->featureDLSS && currentUpscaleMethod == UpscaleMethod::kDLSS)
		currentUpscaleMethod = UpscaleMethod::kFSR;

	if ((currentUpscaleMethod == UpscaleMethod::kDLSS && IsFeatureRequestBlocked(FeatureRequest::kDLSS)) ||
		(IsSharedTemporalSR(currentUpscaleMethod) && IsFeatureRequestBlocked(FeatureRequest::kFSR))) {
		currentUpscaleMethod = UpscaleMethod::kSpatialFallback;
	}

	return currentUpscaleMethod;
}

void Upscaling::SelectFGProviderAtStartup(bool dlssSupported)
{
	if (fgProviderSelected) return;
	// Non-ENB creates its swapchain before kGameDataReady loads settings.
	LoadSettings();
	fgProviderSelected = true;
	dlssgAdapterSupported = dlssSupported;
	appliedFGPreference = std::min(settings.frameGenerationProvider, 2u);
	activeFGProvider = static_cast<FGProvider>(appliedFGPreference);
	if (activeFGProvider == FGProvider::DLSSG && !dlssSupported) UseXeFGFallback();
	logger::info("[Frame Generation] Startup preference={} selected={}", appliedFGPreference, GetFGProviderName());
}
Upscaling::FGProvider Upscaling::ResolveFGPreference(uint preference, DXGI_FORMAT format) const
{
	if (format == DXGI_FORMAT_R16G16B16A16_FLOAT) return FGProvider::FSR;
	const auto selected = static_cast<FGProvider>(preference);
	return selected == FGProvider::DLSSG && !dlssgAdapterSupported ? FGProvider::XeSS : selected;
}

void Upscaling::ApplyFGProviderPreference(DXGI_FORMAT format)
{
	appliedFGPreference = settings.frameGenerationProvider;
	activeFGProvider = ResolveFGPreference(appliedFGPreference, format);

	auto* streamline = Streamline::GetSingleton();
	streamline->featureDLSSG = activeFGProvider == FGProvider::DLSSG && dlssgAdapterSupported;
	ClearFeatureRequestFailure(FeatureRequest::kDLSSG);
	ClearFeatureRequestFailure(FeatureRequest::kFSRFrameGeneration);
	streamline->RequestTemporalReset();
	logger::info("[Frame Generation] Runtime preference={} selected={}", appliedFGPreference, GetFGProviderName());
}

void Upscaling::UseXeFGFallback()
{
	activeFGProvider = FGProvider::XeSS;
	logger::info("[Frame Generation] DLSS-G unavailable; selecting XeSS FG");
}
void Upscaling::UseFSRFGFallback()
{
	activeFGProvider = FGProvider::FSR;
	logger::info("[Frame Generation] FP16/scRGB output; selecting FSR FG for this session");
}
void Upscaling::DisableFGProvider()
{
	activeFGProvider = FGProvider::Unavailable;
	logger::warn("[Frame Generation] Selected provider unavailable; FG disabled. Select another FG provider.");
}
const char* Upscaling::GetFGProviderName() const
{
	switch (activeFGProvider) {
	case FGProvider::DLSSG: return "DLSS-G";
	case FGProvider::FSR: return "FSR FG";
	case FGProvider::XeSS: return "XeSS FG";
	default: return "Unavailable";
	}
}
bool Upscaling::ShouldUseFrameGeneration(bool a_checkMenu)
{
	if (a_checkMenu) return IsFrameGenerationActive();
	return !FGProviderChangePending() && activeFGProvider == FGProvider::DLSSG && Streamline::GetSingleton()->featureDLSSG &&
		(settings.frameGenerationMode != 0 || settings.dynamicMFGEnabled != 0);
}
bool Upscaling::ShouldUseExternalFrameGeneration(bool a_checkMenu)
{
	if (a_checkMenu) return IsExternalFrameGenerationActive();
	return !FGProviderChangePending() && (activeFGProvider == FGProvider::FSR || activeFGProvider == FGProvider::XeSS) &&
		settings.frameGenerationMode != 0 && DX12SwapChain::GetSingleton()->IsReady();
}

bool Upscaling::IsFeatureRequestBlocked(FeatureRequest a_feature) const
{
	const auto index = static_cast<std::size_t>(a_feature);
	if (index >= featureRetryBlocks.size()) {
		return false;
	}

	const auto& block = featureRetryBlocks[index];
	if (!block.active) return false;
	if (block.requiresConfigurationChange) return true;
	if (a_feature == FeatureRequest::kDLSS || a_feature == FeatureRequest::kFSR) {
		return GetTickCount64() < block.retryAfterTick;
	}
	return CurrentGameFrame() < block.retryGameFrame;
}

void Upscaling::ClearFeatureRequestFailure(FeatureRequest a_feature)
{
	const auto index = static_cast<std::size_t>(a_feature);
	if (index >= featureRetryBlocks.size()) {
		return;
	}

	featureRetryBlocks[index] = {};
}

void Upscaling::ClearFrameFeatureRequests()
{
	frameGenerationInputsWanted = false;
	frameGenerationActive = false;
	externalFrameGenerationActive = false;
	d3d12DLSSActive = false;
	const bool frameGenerationSettingEnabled = !FGProviderChangePending() && (settings.frameGenerationMode != 0 || (activeFGProvider == FGProvider::DLSSG && settings.dynamicMFGEnabled != 0));
	dlssgMenuResumeReady = !frameGenerationSettingEnabled;
	dlssgStableGameplayFrames = frameGenerationSettingEnabled ? 0 : kDLSSGResumeStableFrames;

	auto streamline = Streamline::GetSingleton();
	if (streamline->dlssgActive || streamline->HasPendingDLSSGDisable()) {
		streamline->RequestDLSSGDisable();
	}

	for (std::size_t i = 0; i < dlssgInputsReady.size(); ++i) {
		dlssgInputsReady[i] = false;
		externalFrameGenerationInputsReady[i] = false;
		fsrD3D12InputsReady[i] = false;
		dlssD3D12InputsReady[i] = false;
		dlssD3D12Sharpened[i] = false;
		dlssD3D12TransparencyMaskReady[i] = false;
		dlssgInputFrameTokenIndices[i] = std::numeric_limits<uint32_t>::max();
		dlssgInputRenderSizes[i] = { 0.0f, 0.0f };
		dlssgInputDisplaySizes[i] = { 0.0f, 0.0f };
	}
}

void Upscaling::ReportFeatureRequestFailure(FeatureRequest a_feature, std::string_view a_context, bool a_retryable)
{
	const auto index = static_cast<std::size_t>(a_feature);
	if (index >= featureRetryBlocks.size()) {
		return;
	}

	const bool temporalSR = a_feature == FeatureRequest::kDLSS || a_feature == FeatureRequest::kFSR;
	if (temporalSR && IsFeatureRequestBlocked(a_feature)) {
		ClearFrameFeatureRequests();
		return;
	}
	const auto currentGameFrame = CurrentGameFrame();
	auto& block = featureRetryBlocks[index];
	if (!block.requiresConfigurationChange && (temporalSR || block.lastFailureGameFrame != currentGameFrame)) {
		if (block.consecutiveFailures < std::numeric_limits<uint32_t>::max()) {
			++block.consecutiveFailures;
		}
		block.lastFailureGameFrame = currentGameFrame;
	}
	if (temporalSR && !a_retryable) {
		block.active = true;
		block.requiresConfigurationChange = true;
		block.retryAfterTick = 0;
	} else if (temporalSR && !block.requiresConfigurationChange) {
		block.active = true;
		block.retryAfterTick = GetTickCount64() + FeatureRetryPolicy::DelayMilliseconds(block.consecutiveFailures);
	} else if (!temporalSR && block.consecutiveFailures >= kFeatureFailuresBeforeRetryBlock) {
		block.active = true;
		block.retryGameFrame = currentGameFrame + kFeatureRetryGameFrames;
	}

	ClearFrameFeatureRequests();

	const auto cameraProjection = Util::GetCameraProjection();
	const auto* cameraState = cameraProjection.cameraState;
	const auto* ui = RE::UI::GetSingleton();
	const auto menuMode = ui ? ui->menuMode : 0;
	const auto itemMenuMode = ui ? ui->itemMenuMode.load_unchecked() : 0;
	const auto freezeFrameMenuBG = ui ? ui->freezeFrameMenuBG : 0;
	const auto freezeFramePause = ui ? ui->freezeFramePause : 0;

	const auto retryState = block.requiresConfigurationChange ? "configuration-change" : block.active ? "cooldown" : "unblocked";
	const auto retryDetails = temporalSR ?
		std::format("attempts={} state={} retryTick={}", block.consecutiveFailures, retryState, block.retryAfterTick) :
		std::format("failures={} state={} retryFrame={}", block.consecutiveFailures, retryState, block.retryGameFrame);
	logger::warn(
		"[Upscaling] {} request failed in {}; {} currentFrame={} "
		"ui(menu={} item={} freezeBG={} freezePause={}) "
		"worldCamera(state={} reference={} jitter={} matrixFov={} fov={})",
		FeatureRequestName(a_feature),
		a_context,
		retryDetails,
		currentGameFrame,
		menuMode,
		itemMenuMode,
		freezeFrameMenuBG,
		freezeFramePause,
		static_cast<const void*>(cameraState),
		cameraState ? static_cast<const void*>(cameraState->referenceCamera) : nullptr,
		cameraState ? cameraState->useJitter : false,
		cameraProjection.usedMatrixFOV,
		cameraProjection.cameraFOV);
}

void Upscaling::CheckResources()
{
	FrameTiming::CpuScope timing("Upscaling.CheckResources");
	static auto previousResourceUpscaleMethodNoMenu = UpscaleMethod::kDisabled;

	auto streamline = Streamline::GetSingleton();
	auto fidelityFX = FidelityFX::GetSingleton();
	auto resourceUpscaleMethodNoMenu = static_cast<UpscaleMethod>(settings.upscaleMethodPreference);
	if (resourceUpscaleMethodNoMenu == UpscaleMethod::kSpatialFallback) {
		resourceUpscaleMethodNoMenu = streamline->featureDLSS ? UpscaleMethod::kDLSS : UpscaleMethod::kFSR;
	}
	if (!streamline->featureDLSS && resourceUpscaleMethodNoMenu == UpscaleMethod::kDLSS) {
		resourceUpscaleMethodNoMenu = UpscaleMethod::kFSR;
	}
	const bool dx12Ready = DX12SwapChain::GetSingleton()->CanEvaluateD3D12();
	if ((resourceUpscaleMethodNoMenu == UpscaleMethod::kDLSS || IsSharedTemporalSR(resourceUpscaleMethodNoMenu)) && !dx12Ready) {
		resourceUpscaleMethodNoMenu = UpscaleMethod::kDisabled;
	}
	if (ENBRenderDomain::Get().Active() && resourceUpscaleMethodNoMenu == UpscaleMethod::kDisabled) {
		// The immutable low-res scene still needs a display-sized spatial resolve.
		resourceUpscaleMethodNoMenu = UpscaleMethod::kSpatialFallback;
	}

	// Detect configured upscaler changes and manage resources accordingly.
	// kSpatialFallback is a temporary retry-blocked runtime mode and must not
	// tear down the SDK resources it is standing in for.
	if (previousResourceUpscaleMethodNoMenu != resourceUpscaleMethodNoMenu) {
		if (dx12Ready) {
			// SDK feature destruction and shared-resource release are only safe
			// after all queued evaluations and intercepted Presents have drained.
			// Switching SR/FG/NR resources can release D3D11 shared textures as
			// well as D3D12 resources (especially in the ENB path). Drain both
			// directions before destroying the old method's resources.
			if (!DX12SwapChain::GetSingleton()->WaitForInteropIdle()) {
				return;  // Keep the old resources and retry the transaction next frame.
			}
		}
		for (std::size_t i = 0; i < dlssD3D12InputsReady.size(); ++i) {
			dlssgInputsReady[i] = false;
			externalFrameGenerationInputsReady[i] = false;
			fsrD3D12InputsReady[i] = false;
			dlssD3D12InputsReady[i] = false;
		}

		DeferNRUntilPresent();
		nrMotionHistoryValid = false;
		streamline->RequestTemporalReset();
		// Clean up resources from the previous upscaling method
		if (previousResourceUpscaleMethodNoMenu == UpscaleMethod::kFSR)
			fidelityFX->DestroyFSRResources();  // Switching away from FSR
		else if (previousResourceUpscaleMethodNoMenu == UpscaleMethod::kXeSS)
			XeSS::GetSingleton()->DestroySR();
		else if (previousResourceUpscaleMethodNoMenu == UpscaleMethod::kDLSS)
			streamline->DestroyDLSSResources();  // Switching away from DLSS

		// Create resources for the new upscaling method
		if (resourceUpscaleMethodNoMenu == UpscaleMethod::kDisabled)
			DestroyUpscalingResources();  // Transitioning to disabled
		else if (resourceUpscaleMethodNoMenu == UpscaleMethod::kFSR)
			fidelityFX->CreateFSRResources();  // Switching to FSR
		// DLSS inputs/output and FG dilation are allocated by their consumers.

		previousResourceUpscaleMethodNoMenu = resourceUpscaleMethodNoMenu;
	}
}

ID3D11ComputeShader* Upscaling::GetDilateMotionVectorCS()
{
	if (!dilateMotionVectorCS) {
		logger::debug("Compiling DilateMotionVectorCS.hlsl");
		dilateMotionVectorCS.attach((ID3D11ComputeShader*)Util::CompileShader(L"Data/F4SE/Plugins/Upscaling/DilateMotionVectorCS.hlsl", {}, "cs_5_0"));
	}
	return dilateMotionVectorCS.get();
}

ID3D11ComputeShader* Upscaling::GetOverrideLinearDepthCS()
{
	if (!overrideLinearDepthCS) {
		logger::debug("Compiling OverrideLinearDepthCS.hlsl");
		overrideLinearDepthCS.attach((ID3D11ComputeShader*)Util::CompileShader(L"Data/F4SE/Plugins/Upscaling/OverrideLinearDepthCS.hlsl", {}, "cs_5_0"));
	}
	return overrideLinearDepthCS.get();
}

ID3D11ComputeShader* Upscaling::GetOverrideDepthCS()
{
	if (!overrideDepthCS) {
		logger::debug("Compiling OverrideDepthCS.hlsl");
		overrideDepthCS.attach((ID3D11ComputeShader*)Util::CompileShader(L"Data/F4SE/Plugins/Upscaling/OverrideDepthCS.hlsl", {}, "cs_5_0"));
	}
	return overrideDepthCS.get();
}

ID3D11ComputeShader* Upscaling::GetCopyDepthToFrameGenerationCS()
{
	if (!copyDepthToFrameGenerationCS) {
		logger::debug("Compiling CopyDepthToSharedBufferCS.hlsl");
		copyDepthToFrameGenerationCS.attach((ID3D11ComputeShader*)Util::CompileShader(L"Data/F4SE/Plugins/FrameGeneration/CopyDepthToSharedBufferCS.hlsl", {}, "cs_5_0"));
	}
	return copyDepthToFrameGenerationCS.get();
}

ID3D11ComputeShader* Upscaling::GetGenerateFrameGenerationBuffersCS(bool guides, bool warp)
{
	const auto index = !warp ? 0 : guides ? 1 : 2;
	constexpr const char* entry[]{ "main", "WithWarp", "WarpOnly" };
	auto& shader = generateFrameGenerationBuffersCS[index];
	if (!shader) {
		logger::debug("Compiling GenerateSharedBuffersCS.hlsl ({})", entry[index]);
		shader.attach(static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data/F4SE/Plugins/FrameGeneration/GenerateSharedBuffersCS.hlsl", {}, "cs_5_0", entry[index])));
	}
	return shader.get();
}

ID3D11ComputeShader* Upscaling::GetGenerateDLSSTransparencyMaskCS()
{
	if (!generateDLSSTransparencyMaskCS) {
		logger::debug("Compiling GenerateDLSSTransparencyMaskCS.hlsl");
		generateDLSSTransparencyMaskCS.attach((ID3D11ComputeShader*)Util::CompileShader(L"Data/F4SE/Plugins/Upscaling/GenerateDLSSTransparencyMaskCS.hlsl", {}, "cs_5_0"));
	}
	return generateDLSSTransparencyMaskCS.get();
}

ID3D11ComputeShader* Upscaling::GetSpatialFallbackUpscaleCS()
{
	if (!spatialFallbackUpscaleCS) {
		static constexpr const char* shaderSource = R"(
Texture2D<float4> InputColor : register(t0);
RWTexture2D<float4> OutputColor : register(u0);

cbuffer UpscalingCB : register(b0)
{
	uint2 ScreenSize;
	uint2 RenderSize;
	float4 CameraData;
};

[numthreads(8, 8, 1)]
void main(uint3 dispatchThreadID : SV_DispatchThreadID)
{
	if (dispatchThreadID.x >= ScreenSize.x || dispatchThreadID.y >= ScreenSize.y) {
		return;
	}

	const float2 uv = (float2(dispatchThreadID.xy) + 0.5f) / float2(ScreenSize);
	const float2 sourcePos = uv * float2(RenderSize) - 0.5f;
	const int2 sourceBase = int2(floor(sourcePos));
	const float2 fraction = frac(sourcePos);
	const int2 maxCoord = int2(RenderSize) - 1;
	const int2 p00 = clamp(sourceBase, int2(0, 0), maxCoord);
	const int2 p10 = clamp(sourceBase + int2(1, 0), int2(0, 0), maxCoord);
	const int2 p01 = clamp(sourceBase + int2(0, 1), int2(0, 0), maxCoord);
	const int2 p11 = clamp(sourceBase + int2(1, 1), int2(0, 0), maxCoord);

	const float4 c00 = InputColor.Load(int3(p00, 0));
	const float4 c10 = InputColor.Load(int3(p10, 0));
	const float4 c01 = InputColor.Load(int3(p01, 0));
	const float4 c11 = InputColor.Load(int3(p11, 0));
	OutputColor[dispatchThreadID.xy] = lerp(lerp(c00, c10, fraction.x), lerp(c01, c11, fraction.x), fraction.y);
}
)";

		winrt::com_ptr<ID3DBlob> shaderBlob;
		shaderBlob.attach(CompileInlineShader(shaderSource, "main", "cs_5_0"));
		if (!shaderBlob) {
			return nullptr;
		}

		static auto rendererData = RE::BSGraphics::GetRendererData();
		auto device = reinterpret_cast<ID3D11Device*>(rendererData->device);
		DX::ThrowIfFailed(device->CreateComputeShader(shaderBlob->GetBufferPointer(), shaderBlob->GetBufferSize(), nullptr, spatialFallbackUpscaleCS.put()));
	}

	return spatialFallbackUpscaleCS.get();
}

ID3D11PixelShader* Upscaling::GetBSImagespaceShaderSSLRRaytracing()
{
	if (!BSImagespaceShaderSSLRRaytracing) {
		logger::debug("Compiling BSImagespaceShaderSSLRRaytracing.hlsl");
		BSImagespaceShaderSSLRRaytracing.attach((ID3D11PixelShader*)Util::CompileShader(L"Data/F4SE/Plugins/Upscaling/BSImagespaceShaderSSLRRaytracing.hlsl", {}, "ps_5_0"));
	}
	return BSImagespaceShaderSSLRRaytracing.get();
}

ConstantBuffer* Upscaling::GetUpscalingCB()
{
	static std::unique_ptr<ConstantBuffer> upscalingCB = nullptr;

	if (!upscalingCB) {
		logger::debug("Creating UpscalingCB");
		upscalingCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<UpscalingCB>());
	}
	return upscalingCB.get();
}

void Upscaling::UpdateAndBindUpscalingCB(ID3D11DeviceContext* a_context, float2 a_screenSize, float2 a_renderSize)
{
	static auto cameraNear = reinterpret_cast<float*>(REL::ID{ 57985, 2712882 }.address());
	static auto cameraFar = reinterpret_cast<float*>(REL::ID{ 958877, 2712883 }.address());

	float4 cameraData{};
	cameraData.x = *cameraFar;
	cameraData.y = *cameraNear;
	cameraData.z = cameraData.x - cameraData.y;
	cameraData.w = cameraData.x * cameraData.y;

	UpscalingCB upscalingData;
	upscalingData.ScreenSize[0] = static_cast<uint>(a_screenSize.x);
	upscalingData.ScreenSize[1] = static_cast<uint>(a_screenSize.y);
	upscalingData.RenderSize[0] = static_cast<uint>(a_renderSize.x);
	upscalingData.RenderSize[1] = static_cast<uint>(a_renderSize.y);
	upscalingData.CameraData = cameraData;

	auto upscalingCB = GetUpscalingCB();
	upscalingCB->Update(upscalingData);

	auto upscalingBuffer = upscalingCB->CB();
	a_context->CSSetConstantBuffers(0, 1, &upscalingBuffer);
}

void Upscaling::UpdateGameSettings()
{
	static auto imageSpaceManager = RE::ImageSpaceManager::GetSingleton();
	static REL::Relocation<uint32_t*> enableTAA{ REL::ID{ 460417, 2704658 } };
	static bool ownsAA = false;
	static uint32_t savedTAA = 0;
	static bool savedFXAA = false;

	// Main temporarily changes TAA while freezing a menu background. Wait
	// until it restores its state before taking or relinquishing ownership.
	if (EngineOwnsFrozenBackground()) return;

	const bool needsGameAAState = upscaleMethodNoMenu != UpscaleMethod::kDisabled;
	if (!needsGameAAState && !ownsAA) return;

	auto& fxaa = imageSpaceManager->effectList[17]->isActive;
	if (!needsGameAAState) {
		*enableTAA = savedTAA;
		fxaa = savedFXAA;
		ownsAA = false;
		logger::info("[Upscaling] Restored game anti-aliasing state TAA={} FXAA={}", savedTAA, savedFXAA);
		return;
	}

	if (!ownsAA) {
		savedTAA = *enableTAA;
		savedFXAA = fxaa;
		ownsAA = true;
		logger::info("[Upscaling] Saved game anti-aliasing state TAA={} FXAA={}", savedTAA, savedFXAA);
	}
	fxaa = false;
	if (*enableTAA == 0) *enableTAA = 1;
}

void Upscaling::UpdateUpscaling()
{
	FrameTiming::CpuScope timing("Upscaling.Update");
	static auto gameViewport = Util::State_GetSingleton();
	static auto renderTargetManager = Util::RenderTargetManager_GetSingleton();

	auto streamline = Streamline::GetSingleton();
	const auto temporalFeaturesWereBlocked = temporalFeaturesBlocked;
	temporalFeaturesBlocked = ShouldBlockTemporalFeatures();
	const bool suspendMenuNR = settings.dlssNRDisableInMenus != 0 &&
		(temporalFeaturesBlocked || DX12SwapChain::GetSingleton()->IsLoadingScreen());
	if (nrMenuSuspended != suspendMenuNR) {
		nrMenuSuspended = suspendMenuNR;
		nrMotionHistoryValid = false;
		if (settings.dlssNREnabled) {
			if (!nrMenuSuspended) DeferNRUntilPresent();
			logger::info("[DLSS-NR] Menu suspension {}", nrMenuSuspended ? "active" : "ended");
		}
	}
	if (temporalFeaturesWereBlocked != temporalFeaturesBlocked) {
		streamline->RequestTemporalReset();
	}
	const auto* swap = DX12SwapChain::GetSingleton();
	const bool dx12Ready = swap->CanEvaluateD3D12();

	upscaleMethodNoMenu = static_cast<UpscaleMethod>(settings.upscaleMethodPreference);
	if ((upscaleMethodNoMenu == UpscaleMethod::kDLSS || IsSharedTemporalSR(upscaleMethodNoMenu)) && !dx12Ready) {
		upscaleMethodNoMenu = UpscaleMethod::kDisabled;
	}
	if (!streamline->featureDLSS && upscaleMethodNoMenu == UpscaleMethod::kDLSS) {
		upscaleMethodNoMenu = UpscaleMethod::kFSR;
	}
	if ((upscaleMethodNoMenu == UpscaleMethod::kDLSS && IsFeatureRequestBlocked(FeatureRequest::kDLSS)) ||
		(IsSharedTemporalSR(upscaleMethodNoMenu) && IsFeatureRequestBlocked(FeatureRequest::kFSR))) {
		upscaleMethodNoMenu = UpscaleMethod::kSpatialFallback;
	}

	const bool frameGenerationSettingEnabled = !FGProviderChangePending() && (settings.frameGenerationMode != 0 || (activeFGProvider == FGProvider::DLSSG && settings.dynamicMFGEnabled != 0));
	const bool upscalerSelected = upscaleMethodNoMenu != UpscaleMethod::kDisabled;
	const bool menuBlocksTemporal = temporalFeaturesBlocked;
	const bool customRenderingMenu = IsCustomRenderingMenuOpen();
	const bool upscalingBlocked = ShouldBlockUpscaling();
	const bool windowUnavailable = swap->IsReady() && swap->IsWindowUnavailable();

	// Ordinary pause/overlay menus keep SR/NR active. Custom-rendering menus use
	// the native game path with SR, NR, and FG all disabled.
	upscaleMethod = upscalingBlocked ? UpscaleMethod::kDisabled : upscaleMethodNoMenu;
	const auto& enbDomain = ENBRenderDomain::Get();
	const bool virtualENB = enbDomain.Active();
	const bool nativeScene = !windowUnavailable && !upscalingBlocked &&
		settings.upscaleMethodPreference == static_cast<uint>(UpscaleMethod::kDisabled) &&
		(!virtualENB || (enbDomain.Width() == swap->swapChainDesc.Width && enbDomain.Height() == swap->swapChainDesc.Height));
	const bool nativeFGPath = nativeScene && frameGenerationSettingEnabled;
	const bool nativeWarp = nativeScene && FrameWarp::Selected(settings.reflexMode) && swap->FrameWarpAvailable();
	if (virtualENB && upscaleMethod == UpscaleMethod::kDisabled && !windowUnavailable && !nativeFGPath && !nativeWarp) {
		upscaleMethod = UpscaleMethod::kSpatialFallback;
	}

	const bool menuBlocksUpscaling = upscalerSelected && upscalingBlocked;
	const bool nativeFGBlockedByMenu = settings.upscaleMethodPreference == static_cast<uint>(UpscaleMethod::kDisabled) &&
		(menuBlocksTemporal || customRenderingMenu);
	const bool dlssgHeldThroughMenu =
		menuBlocksUpscaling &&
		!customRenderingMenu &&
		!windowUnavailable &&
		frameGenerationSettingEnabled &&
		activeFGProvider == FGProvider::DLSSG && streamline->featureDLSSG;
	const bool menuSuspendsD3D12DLSS =
		menuBlocksUpscaling &&
		!dlssgHeldThroughMenu &&
		upscaleMethodNoMenu == UpscaleMethod::kDLSS &&
		streamline->UsesD3D12() &&
		streamline->featureDLSS;
	const bool resumeD3D12DLSSFromMenu = d3d12DLSSMenuSuspended && !menuBlocksUpscaling;

	if (!frameGenerationSettingEnabled) {
		dlssgMenuResumeReady = true;
		dlssgStableGameplayFrames = kDLSSGResumeStableFrames;
	} else if ((menuBlocksUpscaling && !dlssgHeldThroughMenu) || nativeFGBlockedByMenu) {
		dlssgMenuResumeReady = false;
		dlssgStableGameplayFrames = 0;
	} else if (!dlssgMenuResumeReady && (upscaleMethod != UpscaleMethod::kDisabled || dlssgHeldThroughMenu || nativeFGPath)) {
		dlssgStableGameplayFrames = std::min<uint32_t>(dlssgStableGameplayFrames + 1, kDLSSGResumeStableFrames);
		dlssgMenuResumeReady = dlssgStableGameplayFrames >= kDLSSGResumeStableFrames;
	} else if (upscaleMethod == UpscaleMethod::kDisabled && !dlssgHeldThroughMenu) {
		dlssgStableGameplayFrames = 0;
	}

	if (menuSuspendsD3D12DLSS && !d3d12DLSSMenuSuspended) {
		for (std::size_t i = 0; i < dlssgInputsReady.size(); ++i) {
			dlssD3D12InputsReady[i] = false;
			dlssD3D12Sharpened[i] = false;
			dlssD3D12TransparencyMaskReady[i] = false;
			dlssgInputFrameTokenIndices[i] = std::numeric_limits<uint32_t>::max();
			dlssgInputRenderSizes[i] = { 0.0f, 0.0f };
			dlssgInputDisplaySizes[i] = { 0.0f, 0.0f };
		}
		d3d12DLSSMenuSuspended = true;
	} else if (resumeD3D12DLSSFromMenu) {
		d3d12DLSSMenuSuspended = false;
	}

	const bool generatorPresenterReady = swap->CanUseD3D12FrameGeneration();
	const bool dlssgAllowed = generatorPresenterReady && activeFGProvider == FGProvider::DLSSG && frameGenerationSettingEnabled &&
		!DX12SwapChain::GetSingleton()->IsLoadingRecoveryPending() &&
		streamline->featureDLSSG &&
		streamline->slDLSSGSetOptions &&  // DLSS-G Present hooks loaded on this presenter
		!customRenderingMenu &&
		!IsFeatureRequestBlocked(FeatureRequest::kDLSSG) &&
		(!menuBlocksTemporal || dlssgHeldThroughMenu) &&
		(dlssgHeldThroughMenu || dlssgMenuResumeReady);
	externalFrameGenerationActive =
		!DX12SwapChain::GetSingleton()->IsLoadingRecoveryPending() &&
		(upscalerSelected || nativeFGPath) &&
		frameGenerationSettingEnabled &&
		generatorPresenterReady &&
		(activeFGProvider == FGProvider::FSR || activeFGProvider == FGProvider::XeSS) &&
		!IsFeatureRequestBlocked(FeatureRequest::kFSRFrameGeneration) &&
		!customRenderingMenu &&
		!menuBlocksTemporal &&
		dlssgMenuResumeReady;
	frameGenerationActive =
		!externalFrameGenerationActive &&
		dlssgAllowed;
	if (ENBRenderDomain::Get().qualityChangePending) {
		frameGenerationActive = false;
		externalFrameGenerationActive = false;
	}
	if (virtualENB && !nativeFGPath && upscaleMethod != UpscaleMethod::kDLSS && !IsSharedTemporalSR(upscaleMethod)) {
		frameGenerationActive = false;
		externalFrameGenerationActive = false;
	}
	d3d12DLSSActive =
		streamline->UsesD3D12() &&
		upscaleMethod == UpscaleMethod::kDLSS &&
		streamline->featureDLSS;
	// SR and Frame Warp keep their engine depth. Only interpolation needs full-frame patched guides.
	frameGenerationInputsWanted = dx12Ready && (frameGenerationActive || externalFrameGenerationActive);

	// SR/NR remain in their render-resolution domain through ordinary pause /
	// overlay menus. Custom-rendering menus use the native game path and skip
	// SR, NR, and FG entirely.
	const auto effectiveQualityMode = GetEffectiveQualityMode(upscaleMethod, settings.qualityMode);
	float resolutionScale = upscaleMethod == UpscaleMethod::kDisabled ? 1.0f : 1.0f / GetUpscaleRatioFromQualityMode(effectiveQualityMode);
	if (virtualENB) {
		resolutionScale = static_cast<float>(ENBRenderDomain::Get().Width()) / DX12SwapChain::GetSingleton()->swapChainDesc.Width;
	}

	// Calculate mipmap LOD bias
	// Example: 0.67 scale -> log2(0.67) = -0.58
	float currentMipBias = std::log2f(resolutionScale);

	if (upscaleMethodNoMenu == UpscaleMethod::kDLSS ||
		IsSharedTemporalSR(upscaleMethodNoMenu) ||
		upscaleMethodNoMenu == UpscaleMethod::kSpatialFallback) {
		currentMipBias -= 1.0f;
	}

	if (!menuBlocksUpscaling) {
		UpdateSamplerStates(currentMipBias);
	}
	// Re-evaluate options/backend/extent before allocating this frame's resources.
	// Unchanged estimates do not write or log; menu transitions don't drop budgets.
	UpdateTextureMemoryUpgradeReserve();
	UpdateRenderTargets(virtualENB ? 1.0f : resolutionScale, virtualENB ? 1.0f : resolutionScale);
	UpdateGameSettings();

	auto displayWidth = gameViewport->screenWidth;
	auto displayHeight = gameViewport->screenHeight;
	if (upscalingTexture) {
		displayWidth = upscalingTexture->desc.Width;
		displayHeight = upscalingTexture->desc.Height;
	}
	if (virtualENB) {
		displayWidth = DX12SwapChain::GetSingleton()->swapChainDesc.Width;
		displayHeight = DX12SwapChain::GetSingleton()->swapChainDesc.Height;
	}

	const bool spatialENB = virtualENB && upscaleMethod == UpscaleMethod::kSpatialFallback;
	if (upscaleMethod == UpscaleMethod::kDisabled || spatialENB) {
		jitter = { 0.0f, 0.0f };
		osdRenderSize = { static_cast<float>(displayWidth), static_cast<float>(displayHeight) };
		osdNativeSize = osdRenderSize;
		gameViewport->offsetX = 0.0f;
		gameViewport->offsetY = 0.0f;
	}

	// Apply TAA jitter (shifts projection matrix sub-pixel per frame)
	if (upscaleMethod != UpscaleMethod::kDisabled && !spatialENB) {
		auto renderWidth = virtualENB ? ENBRenderDomain::Get().Width() : static_cast<uint>(static_cast<float>(displayWidth) * resolutionScale);
		auto renderHeight = virtualENB ? ENBRenderDomain::Get().Height() : static_cast<uint>(static_cast<float>(displayHeight) * resolutionScale);
		auto phaseCount = GetJitterPhaseCount(renderWidth, displayWidth);
		GetJitterOffset(&jitter.x, &jitter.y, gameViewport->frameCount, phaseCount);

		// FO4 applies the projection offset across the entire backing target.
		// Dynamic resolution draws into a subrect. The ENB domain resizes the target itself.
		const bool dlssSubrect = upscaleMethod == UpscaleMethod::kDLSS && !virtualENB;
		gameViewport->offsetX = 2.0f * -jitter.x / static_cast<float>(dlssSubrect ? displayWidth : renderWidth);
		gameViewport->offsetY = 2.0f * jitter.y / static_cast<float>(dlssSubrect ? displayHeight : renderHeight);
		osdRenderSize = { static_cast<float>(renderWidth), static_cast<float>(renderHeight) };
		osdNativeSize = { static_cast<float>(displayWidth), static_cast<float>(displayHeight) };
	}

	// Hand the engine ratios that make a WHOLE number of pixels (the render size this plugin already uses, floored). A fractional width (3440 x 0.6667 =
	// 2293.33) is kept by one of the engine's viewport setters and cut to 2293 by another, so the effect-shader overlays (F4EE body overlays, tattoos) drawn
	// after the water pass sit a third of a pixel off the body they copy and lose the depth test on every triangle sloping one way.
	auto wholeRatio = [](uint a_display, float a_scale) {
		const float display = static_cast<float>(a_display);
		const float whole = std::floor(display * a_scale);
		float ratio = whole / display;
		while (display * ratio < whole) {
			ratio = std::nextafter(ratio, 2.0f);
		}
		return ratio;
	};
	originalDynamicHeightRatio = virtualENB ? 1.0f : wholeRatio(displayHeight, resolutionScale);
	originalDynamicWidthRatio = virtualENB ? 1.0f : wholeRatio(displayWidth, resolutionScale);

	SetDynamicResolutionRatio(renderTargetManager, originalDynamicWidthRatio, originalDynamicHeightRatio);

	streamline->UpdateReflex(settings.reflexMode, frameGenerationActive);
	if (!frameGenerationActive) {
		if (streamline->dlssgActive || streamline->HasPendingDLSSGDisable()) {
			streamline->RequestDLSSGDisable();
		}

		for (std::size_t i = 0; i < dlssgInputsReady.size(); ++i) {
			if (dlssgInputsReady[i]) {
				dlssgInputsReady[i] = false;
			}
			if (!externalFrameGenerationActive && externalFrameGenerationInputsReady[i]) {
				externalFrameGenerationInputsReady[i] = false;
			}
		}
	}

	CheckResources();
	g_upscalingUpdateFrame = gameViewport->frameCount;
}

void Upscaling::Upscale(int a_renderTargetIndex)
{
	FrameTiming::CpuScope cpu("Upscaling.Dispatch");
	FrameTiming::Gpu11Scope gpu("Upscaling.Dispatch");
	if (upscaleMethod == UpscaleMethod::kDisabled)
		return;
	if (!upscalingTexture) {
		return;
	}
	NativeInterfaceUI::RenderModelsBeforeUpscale(static_cast<uint32_t>(a_renderTargetIndex));

	static auto rendererData = RE::BSGraphics::GetRendererData();
	auto context = reinterpret_cast<ID3D11DeviceContext*>(rendererData->context);

	auto frameBufferSRV = reinterpret_cast<ID3D11ShaderResourceView*>(rendererData->renderTargets[a_renderTargetIndex].srView);
	if (!frameBufferSRV) {
		logger::warn("[Upscaling] Cannot upscale RT{}: missing SRV", a_renderTargetIndex);
		return;
	}

	winrt::com_ptr<ID3D11Resource> frameBufferOwner;
	frameBufferSRV->GetResource(frameBufferOwner.put());
	auto* frameBufferResource = frameBufferOwner.get();
	if (ENBRenderDomain::Get().Active()) {
		D3D11_TEXTURE2D_DESC sceneDesc{};
		static_cast<ID3D11Texture2D*>(frameBufferResource)->GetDesc(&sceneDesc);
		const auto& domain = ENBRenderDomain::Get();
		if (sceneDesc.Width != domain.Width() || sceneDesc.Height != domain.Height()) {
			OnD3D12TemporalSuspend();
			static bool loggedMismatch = false;
			if (!loggedMismatch) {
				logger::error("[ENB domain] RT{} is {}x{}, expected {}x{}; skipping SDK evaluation (present uses spatial resolve)",
					a_renderTargetIndex, sceneDesc.Width, sceneDesc.Height, domain.Width(), domain.Height());
				loggedMismatch = true;
			}
			return;
		}
	}

	static auto gameViewport = Util::State_GetSingleton();

	const auto& upscaleDesc = upscalingTexture->desc;

	auto displaySize = float2(float(upscaleDesc.Width), float(upscaleDesc.Height));
	auto renderSize = float2(displaySize.x * originalDynamicWidthRatio, displaySize.y * originalDynamicHeightRatio);
	const bool virtualENB = ENBRenderDomain::Get().Active();
	if (virtualENB) {
		const auto& display = DX12SwapChain::GetSingleton()->swapChainDesc;
		renderSize = { static_cast<float>(ENBRenderDomain::Get().Width()), static_cast<float>(ENBRenderDomain::Get().Height()) };
		displaySize = { static_cast<float>(display.Width), static_cast<float>(display.Height) };
	}
	osdRenderSize = renderSize;
	osdNativeSize = displaySize;

	// Only FG's fallback consumes dilated motion. SR/NR use engine guides.
	const bool usePreservedMotionVectors =
		frameGenerationBuffersReady &&
		frameGenerationBuffersFrame == gameViewport->frameCount &&
		frameGenerationMotionVectorTexture &&
		frameGenerationMotionVectorTexture->resource;
	const bool needsDilatedMotionVectors =
		(frameGenerationActive || externalFrameGenerationActive) && !usePreservedMotionVectors;
	if (needsDilatedMotionVectors) {
		const auto feature = frameGenerationActive ? FeatureRequest::kDLSSG : FeatureRequest::kFSRFrameGeneration;
		try {
			EnsureDilatedMotionVectorResource();
		} catch (const std::exception& e) {
			ReportFeatureRequestFailure(feature, e.what());
			return;
		}
		if (!dilatedMotionVectorTexture || !dilatedMotionVectorTexture->uav) {
			ReportFeatureRequestFailure(feature, "motion vector dilation resources");
			return;
		}
	}

	// Keep engine targets bound through validation and allocation. Only the
	// compute/copy path needs them unbound, and it leaves them unbound on exit.
	context->OMSetRenderTargets(0, nullptr, nullptr);
	if (needsDilatedMotionVectors) {
		UpdateAndBindUpscalingCB(context, displaySize, renderSize);

		auto motionVectorSRV = reinterpret_cast<ID3D11ShaderResourceView*>(rendererData->renderTargets[Util::ResolveRenderTarget(Util::RenderTarget::kMotionVectors)].srView);
		auto depthTextureSRV = reinterpret_cast<ID3D11ShaderResourceView*>(rendererData->depthStencilTargets[Util::ResolveDepthStencilTarget(Util::DepthStencilTarget::kMain)].srViewDepth);

		ID3D11ShaderResourceView* motionViews[2] = { motionVectorSRV, depthTextureSRV };
		context->CSSetShaderResources(0, ARRAYSIZE(motionViews), motionViews);

		ID3D11UnorderedAccessView* motionUAVs[1] = { dilatedMotionVectorTexture->uav.get() };
		context->CSSetUnorderedAccessViews(0, ARRAYSIZE(motionUAVs), motionUAVs, nullptr);

		context->CSSetShader(GetDilateMotionVectorCS(), nullptr, 0);

		uint dispatchX = (uint)std::ceil(renderSize.x / 8.0f);
		uint dispatchY = (uint)std::ceil(renderSize.y / 8.0f);
		context->Dispatch(dispatchX, dispatchY, 1);
	}

	// Preserve the existing state cleanup even when SR does not need dilation.
	if (upscaleMethod == UpscaleMethod::kDLSS || IsSharedTemporalSR(upscaleMethod) || frameGenerationActive || externalFrameGenerationActive) {
		// Unbind compute resources
		ID3D11Buffer* nullBuffer = nullptr;
		context->CSSetConstantBuffers(0, 1, &nullBuffer);

		ID3D11ShaderResourceView* views[2] = { nullptr, nullptr };
		context->CSSetShaderResources(0, ARRAYSIZE(views), views);

		ID3D11UnorderedAccessView* uavs[1] = { nullptr };
		context->CSSetUnorderedAccessViews(0, ARRAYSIZE(uavs), uavs, nullptr);

		ID3D11ComputeShader* shader = nullptr;
		context->CSSetShader(shader, nullptr, 0);
	}

	// Execute upscaling
	const bool useD3D12DLSS = d3d12DLSSActive;
	const bool useD3D12FSR = IsSharedTemporalSR(upscaleMethod) && DX12SwapChain::GetSingleton()->IsReady();
	const bool externalFrameGenerationSwapChainReady =
		!externalFrameGenerationActive ||
		DX12SwapChain::GetSingleton()->EnsureExternalFrameGenerationSwapChain();
	bool d3d12FSRInputsReady = false;
	bool presentOverrideUIPrepared = false;
	auto fsrJitter = jitter;
	auto dx12SwapChain = DX12SwapChain::GetSingleton();
	auto prepareD3D12PresentOverrideUI = [&]() {
		if (presentOverrideUIPrepared) {
			return true;
		}
		if (virtualENB) {
			// Clear the ENB scene once at the end of dispatch, after all SR
			// and FG inputs have been captured.
			presentOverrideUIPrepared = true;
			return true;
		}
		if (auto* rtv = reinterpret_cast<ID3D11RenderTargetView*>(rendererData->renderTargets[a_renderTargetIndex].rtView)) {
			const float clearColor[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
			context->ClearRenderTargetView(rtv, clearColor);
		}

		presentOverrideUIPrepared = true;
		return true;
	};
	auto setD3D12PresentOverride = [&](ID3D12Resource* a_finalColor, Texture2D* a_sharedColor, bool a_evaluated) {
		if (!a_finalColor) {
			return false;
		}

		dx12SwapChain->SetPresentOverride(a_finalColor, a_sharedColor, a_evaluated);
		return true;
	};
	auto setD3D12DLSSPresentFinal = [&](ID3D12Resource* a_finalColor) {
		const auto frameIndex = dx12SwapChain->GetFrameIndex();
		if (frameIndex >= dlssD3D12PresentFinal.size()) {
			return;
		}
		// This is an alias of the slot's base or sharpened DLSS output.
		// The allocation owner already fences replacement and teardown.
		dlssD3D12PresentFinal[frameIndex].copy_from(a_finalColor);
	};
	auto getD3D12FSROutput = [&]() -> std::pair<ID3D12Resource*, Texture2D*> {
		const auto frameIndex = dx12SwapChain->GetFrameIndex();
		if (frameIndex < fsrOutputD3D12.size()) {
			return { fsrOutputD3D12[frameIndex].get(), fsrOutputSharedTextures[frameIndex].get() };
		}
		return {};
	};
	auto getD3D12DLSSOutput = [&]() -> std::pair<ID3D12Resource*, Texture2D*> {
		const auto frameIndex = dx12SwapChain->GetFrameIndex();
		if (frameIndex < dlssSharpenedD3D12.size() &&
			dlssD3D12Sharpened[frameIndex] &&
			dlssSharpenedD3D12[frameIndex]) {
			return { dlssSharpenedD3D12[frameIndex].get(), dlssSharpenedSharedTextures[frameIndex].get() };
		}
		if (frameIndex < dlssgHUDLessD3D12.size()) {
			return { dlssgHUDLessD3D12[frameIndex].get(), dlssgHUDLessSharedTextures[frameIndex].get() };
		}
		return {};
	};
	auto copyD3D12FSROutputToD3D11 = [&]() {
		if (virtualENB) {
			return false;
		}
		const auto frameIndex = dx12SwapChain->GetFrameIndex();
		if (frameIndex < fsrOutputSharedTextures.size() && fsrOutputSharedTextures[frameIndex]) {
			context->CopyResource(frameBufferResource, fsrOutputSharedTextures[frameIndex]->resource.get());
			return true;
		}
		return false;
	};
	auto copyD3D12DLSSOutputToD3D11 = [&]() {
		if (virtualENB) {
			return false;
		}
		const auto frameIndex = dx12SwapChain->GetFrameIndex();
		if (frameIndex < dlssSharpenedSharedTextures.size() && dlssD3D12Sharpened[frameIndex] && dlssSharpenedSharedTextures[frameIndex]) {
			context->CopyResource(frameBufferResource, dlssSharpenedSharedTextures[frameIndex]->resource.get());
			return true;
		} else if (frameIndex < dlssgHUDLessSharedTextures.size() && dlssgHUDLessSharedTextures[frameIndex]) {
			context->CopyResource(frameBufferResource, dlssgHUDLessSharedTextures[frameIndex]->resource.get());
			return true;
		}
		return false;
	};
	auto runSpatialFallbackUpscale = [&]() -> std::string_view {
		if (virtualENB) {
			const auto frameIndex = dx12SwapChain->GetFrameIndex();
			if (frameIndex >= enbFallbackD3D12.size()) {
				return "invalid shared frame slot";
			}
			dlssgInputsReady[frameIndex] = false;
			externalFrameGenerationInputsReady[frameIndex] = false;
			frameGenerationActive = externalFrameGenerationActive = false;
			Streamline::GetSingleton()->RequestDLSSGDisable();
			// At native size the engine can keep the world in its backbuffer.
			// No separate scene snapshot, slot wait or transparent UI clear is needed.
			if (upscaleMethod == UpscaleMethod::kSpatialFallback &&
				renderSize.x == displaySize.x && renderSize.y == displaySize.y) {
				dx12SwapChain->SetPresentOverride(nullptr);
				return {};
			}
			if (!dx12SwapChain->WaitForFrameSlot(frameIndex)) {
				return "shared frame slot unavailable";
			}
			// No temporal result this frame: snapshot R and let the present shader
			// resolve R -> D with late UI. Never CopyResource between R and D.
			D3D11_TEXTURE2D_DESC desc{};
			static_cast<ID3D11Texture2D*>(frameBufferResource)->GetDesc(&desc);
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
			desc.MiscFlags = 0;
			EnsureSharedD3D12Texture(this, desc, enbFallbackSharedTextures[frameIndex], enbFallbackD3D12[frameIndex], false);
			context->CopyResource(enbFallbackSharedTextures[frameIndex]->resource.get(), frameBufferResource);
			if (!prepareD3D12PresentOverrideUI() || !setD3D12PresentOverride(
					enbFallbackD3D12[frameIndex].get(), enbFallbackSharedTextures[frameIndex].get(), false)) {
				return "shared presentation output unavailable";
			}
			return {};
		}
		if (!upscalingTexture || !upscalingTexture->srv) {
			return "missing D3D11 input view";
		}

		auto fallbackDesc = upscalingTexture->desc;
		fallbackDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		fallbackDesc.MiscFlags = 0;
		EnsureTexture2D(fallbackDesc, spatialFallbackTexture, false, true);

		auto shader = GetSpatialFallbackUpscaleCS();
		if (!shader || !spatialFallbackTexture || !spatialFallbackTexture->uav) {
			return "missing D3D11 shader or output view";
		}

		context->CopyResource(upscalingTexture->resource.get(), frameBufferResource);
		UpdateAndBindUpscalingCB(context, displaySize, renderSize);

		ID3D11ShaderResourceView* views[] = { upscalingTexture->srv.get() };
		context->CSSetShaderResources(0, ARRAYSIZE(views), views);

		ID3D11UnorderedAccessView* uavs[] = { spatialFallbackTexture->uav.get() };
		context->CSSetUnorderedAccessViews(0, ARRAYSIZE(uavs), uavs, nullptr);

		context->CSSetShader(shader, nullptr, 0);
		context->Dispatch(
			static_cast<UINT>(std::ceil(displaySize.x / 8.0f)),
			static_cast<UINT>(std::ceil(displaySize.y / 8.0f)),
			1);

		ID3D11Buffer* nullBuffer = nullptr;
		context->CSSetConstantBuffers(0, 1, &nullBuffer);
		ID3D11ShaderResourceView* nullViews[] = { nullptr };
		context->CSSetShaderResources(0, ARRAYSIZE(nullViews), nullViews);
		ID3D11UnorderedAccessView* nullUavs[] = { nullptr };
		context->CSSetUnorderedAccessViews(0, ARRAYSIZE(nullUavs), nullUavs, nullptr);
		ID3D11ComputeShader* nullShader = nullptr;
		context->CSSetShader(nullShader, nullptr, 0);

		context->CopyResource(frameBufferResource, spatialFallbackTexture->resource.get());
		return {};
	};
	bool spatialFallbackApplied = false;
	auto runSpatialFallbackNow = [&](std::string_view trigger) {
		if (spatialFallbackApplied) return true;
		static thread_local std::string lastFailure;
		static thread_local std::string_view lastTrigger;
		static thread_local uint32_t lastFailureFrame = 0;
		const auto reportFailure = [&](std::string_view reason) {
			const auto frame = gameViewport->frameCount;
			if (lastFailure != reason || lastTrigger != trigger || frame - lastFailureFrame > 1) {
				logger::warn("[Upscaling] Spatial fallback failed after {}: {}; frame={} slot={} ENB={} render={}x{} display={}x{}",
					trigger, reason, frame, dx12SwapChain->GetFrameIndex(), virtualENB,
					renderSize.x, renderSize.y, displaySize.x, displaySize.y);
				lastFailure = reason;
				lastTrigger = trigger;
			}
			lastFailureFrame = frame;
			return false;
		};
		try {
			const auto reason = runSpatialFallbackUpscale();
			if (!reason.empty()) return reportFailure(reason);
		} catch (const std::exception& e) {
			return reportFailure(e.what());
		}
		lastFailure.clear();
		spatialFallbackApplied = true;
		return true;
	};
	const bool captureDLSSGBeforeSharedSR = virtualENB && frameGenerationActive && IsSharedTemporalSR(upscaleMethod);
	if (upscaleMethod == UpscaleMethod::kDLSS && !useD3D12DLSS) {
		static bool loggedDeprecatedD3D11DLSS = false;
		if (!loggedDeprecatedD3D11DLSS) {
			logger::warn("[Upscaling] D3D11 DLSS SR path is deprecated; using local spatial fallback for this frame");
			loggedDeprecatedD3D11DLSS = true;
		}
		runSpatialFallbackNow("deprecated D3D11 DLSS path");
	}
	else if (IsSharedTemporalSR(upscaleMethod) && useD3D12FSR) {
		auto motionVectorTexture = reinterpret_cast<ID3D11Texture2D*>(rendererData->renderTargets[Util::ResolveRenderTarget(Util::RenderTarget::kMotionVectors)].texture);
		const bool usePatchedFrameGenerationBuffers =
			upscaleMethod == UpscaleMethod::kDisabled &&
			frameGenerationBuffersReady &&
			frameGenerationBuffersFrame == gameViewport->frameCount &&
			frameGenerationMotionVectorTexture &&
			frameGenerationMotionVectorTexture->resource;
		if (usePatchedFrameGenerationBuffers) {
			motionVectorTexture = frameGenerationMotionVectorTexture->resource.get();
		}
		bool d3d12FSRFailureReported = false;
		try {
			d3d12FSRInputsReady = CaptureD3D12FSRInputs(frameBufferResource, motionVectorTexture, fsrJitter, renderSize, displaySize);
		} catch (const std::exception& e) {
			ReportFeatureRequestFailure(FeatureRequest::kFSR, e.what());
			d3d12FSRFailureReported = true;
			d3d12FSRInputsReady = false;
		}
		if (!d3d12FSRInputsReady) {
			if (!d3d12FSRFailureReported) {
				ReportFeatureRequestFailure(FeatureRequest::kFSR, "D3D12 FSR inputs");
			}
			runSpatialFallbackNow("D3D12 FSR input failure");
		} else if (!externalFrameGenerationActive && !captureDLSSGBeforeSharedSR) {
			const auto [fsrOutput, sharedOutput] = getD3D12FSROutput();
			const auto usePresentOverride = fsrOutput != nullptr;
			const auto d3d12Result = dx12SwapChain->EvaluateD3D12WorkForCurrentFrame(false, true, false, !usePresentOverride);
			if (d3d12Result.fsr) {
				if (usePresentOverride && prepareD3D12PresentOverrideUI() && setD3D12PresentOverride(fsrOutput, sharedOutput, true)) {
					// The upscaled scene stays on D3D12; late D3D11 rendering is UI-only.
				} else if (!copyD3D12FSROutputToD3D11()) {
					runSpatialFallbackNow("D3D12 FSR copyback failure");
				}
			} else {
				runSpatialFallbackNow("D3D12 FSR evaluate failure");
			}
		}
	}
	else if (IsSharedTemporalSR(upscaleMethod)) {
		static bool loggedDeprecatedD3D11FSR = false;
		if (!loggedDeprecatedD3D11FSR) {
			logger::warn("[Upscaling] D3D11 FSR path is unavailable; using local spatial fallback for this frame");
			loggedDeprecatedD3D11FSR = true;
		}
		runSpatialFallbackNow("unavailable D3D11 FSR path");
	}
	else if (upscaleMethod == UpscaleMethod::kSpatialFallback) {
		runSpatialFallbackNow("spatial mode");
	}

	if (frameGenerationActive || externalFrameGenerationActive || useD3D12DLSS) {
		ID3D11Texture2D* motionVectorTexture = nullptr;
		if (needsDilatedMotionVectors && dilatedMotionVectorTexture) {
			motionVectorTexture = dilatedMotionVectorTexture->resource.get();
		} else {
			motionVectorTexture = reinterpret_cast<ID3D11Texture2D*>(rendererData->renderTargets[Util::ResolveRenderTarget(Util::RenderTarget::kMotionVectors)].texture);
		}
		const bool usePatchedFrameGenerationBuffers =
			frameGenerationBuffersReady &&
			frameGenerationBuffersFrame == gameViewport->frameCount &&
			frameGenerationMotionVectorTexture &&
			frameGenerationMotionVectorTexture->resource;
		if (usePatchedFrameGenerationBuffers) {
			motionVectorTexture = frameGenerationMotionVectorTexture->resource.get();
		}

		CaptureDLSSGInputs(a_renderTargetIndex, motionVectorTexture, renderSize, displaySize);
		const bool requestedD3D12FSR = d3d12FSRInputsReady && (externalFrameGenerationActive || captureDLSSGBeforeSharedSR);
		const bool requestedD3D12DLSS = useD3D12DLSS;
		const auto frameIndex = dx12SwapChain->GetFrameIndex();
		const bool dlssPresentOverrideReady =
			requestedD3D12DLSS &&
			frameIndex < dlssD3D12InputsReady.size() &&
			dlssD3D12InputsReady[frameIndex] &&
			getD3D12DLSSOutput().first;
		const bool usePresentOverride =
			dlssPresentOverrideReady ||
			(requestedD3D12FSR && getD3D12FSROutput().first);
		const auto d3d12Result = dx12SwapChain->EvaluateD3D12WorkForCurrentFrame(
			requestedD3D12DLSS,
			requestedD3D12FSR,
			externalFrameGenerationActive && externalFrameGenerationSwapChainReady,
			!usePresentOverride);
		if (d3d12Result.fsr) {
			const auto [fsrOutput, sharedOutput] = getD3D12FSROutput();
			if (usePresentOverride && prepareD3D12PresentOverrideUI() && setD3D12PresentOverride(fsrOutput, sharedOutput, true)) {
				// The upscaled scene stays on D3D12; late D3D11 rendering is UI-only.
			} else if (!copyD3D12FSROutputToD3D11()) {
				runSpatialFallbackNow("D3D12 FSR copyback failure");
			}
		} else if (requestedD3D12FSR) {
			runSpatialFallbackNow("D3D12 FSR evaluate failure");
		}
		if (d3d12Result.dlss) {
			const auto [dlssOutput, sharedOutput] = getD3D12DLSSOutput();
			setD3D12DLSSPresentFinal(dlssOutput);
			if (usePresentOverride && prepareD3D12PresentOverrideUI() && setD3D12PresentOverride(dlssOutput, sharedOutput, true)) {
				// The upscaled scene stays on D3D12; late D3D11 rendering is UI-only.
			} else if (!copyD3D12DLSSOutputToD3D11()) {
				runSpatialFallbackNow("D3D12 DLSS copyback failure");
			}
		} else if (requestedD3D12DLSS) {
			runSpatialFallbackNow("D3D12 DLSS evaluate failure");
		}
	}

	if (virtualENB && presentOverrideUIPrepared) {
		if (auto* rtv = reinterpret_cast<ID3D11RenderTargetView*>(rendererData->renderTargets[a_renderTargetIndex].rtView)) {
			const float transparent[4]{};
			context->ClearRenderTargetView(rtv, transparent);
		}
	}
}

void Upscaling::CopyPipboyMaskForSR(uint32_t slot, UINT width, UINT height)
{
	// Called only after the existing shared-input slot wait. No new CPU wait.
	pipboyMaskReady[slot] = false;
	auto* source = PipboyTemporalMask::Current(width, height);
	if (!source) return;
	try {
		D3D11_TEXTURE2D_DESC desc{};
		source->GetDesc(&desc);
		desc.Width = width;
		desc.Height = height;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
		EnsureSharedD3D12Texture(this, desc, pipboyMaskSharedTextures[slot], pipboyMaskD3D12[slot], false);
		const D3D11_BOX box{ 0, 0, 0, width, height, 1 };
		auto* context = reinterpret_cast<ID3D11DeviceContext*>(RE::BSGraphics::GetRendererData()->context);
		context->CopySubresourceRegion(pipboyMaskSharedTextures[slot]->resource.get(), 0, 0, 0, 0, source, 0, &box);
		pipboyMaskReady[slot] = true;
		static UINT loggedWidth = 0;
		static UINT loggedHeight = 0;
		if (loggedWidth != width || loggedHeight != height) {
			logger::info("[Pipboy SR] temporal mask shared for SR slot={} extent={}x{} d3d12={}",
				slot, width, height, static_cast<void*>(pipboyMaskD3D12[slot].get()));
			loggedWidth = width;
			loggedHeight = height;
		}
	} catch (const std::exception& e) {
		logger::warn("[Pipboy SR] Shared mask unavailable: {}", e.what());
	}
}

bool Upscaling::CaptureD3D12FSRInputs(ID3D11Resource* a_sceneColor, ID3D11Texture2D* a_motionVectorTexture, float2 a_jitter, float2 a_renderSize, float2 a_displaySize)
{
	if (!upscalingTexture || !DX12SwapChain::GetSingleton()->IsReady()) {
		return false;
	}

	static auto rendererData = RE::BSGraphics::GetRendererData();
	auto context = reinterpret_cast<ID3D11DeviceContext*>(rendererData->context);
	auto* dx12SwapChain = DX12SwapChain::GetSingleton();
	const auto frameIndex = dx12SwapChain->GetFrameIndex();
	if (frameIndex >= fsrD3D12InputsReady.size()) {
		return false;
	}
	fsrDepthCaptureFrames[frameIndex] = 0;
	fsrD3D12InputsReady[frameIndex] = false;
	nrCapturedGeneration[frameIndex] = nrSettingsGeneration;
	nrEvaluatedGeneration[frameIndex] = 0;
	nrMotionReady[frameIndex] = false;
	nrAfterSR[frameIndex] = settings.dlssNRPosition == 1;
	if (!dx12SwapChain->WaitForFrameSlot(frameIndex, true)) {
		return false;
	}
	static auto gameViewport = Util::State_GetSingleton();
	const bool usePatchedFrameGenerationBuffers =
		upscaleMethod == UpscaleMethod::kDisabled &&
		frameGenerationBuffersReady &&
		frameGenerationBuffersFrame == gameViewport->frameCount &&
		frameGenerationDepthTexture &&
		frameGenerationDepthTexture->resource;

	auto inputDesc = upscalingTexture->desc;
	inputDesc.Width = std::min<UINT>(
		inputDesc.Width,
		std::max(1u, static_cast<UINT>(a_renderSize.x)));
	inputDesc.Height = std::min<UINT>(
		inputDesc.Height,
		std::max(1u, static_cast<UINT>(a_renderSize.y)));
	inputDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
	inputDesc.MiscFlags = 0;
	EnsureSharedD3D12Texture(this, inputDesc, fsrInputSharedTextures[frameIndex], fsrInputD3D12[frameIndex], false);
	// The shared slot snapshots the render rect before the engine reuses its
	// target for UI. It can copy directly from that target.
	const D3D11_BOX colorSourceBox{ 0, 0, 0, inputDesc.Width, inputDesc.Height, 1 };
	context->CopySubresourceRegion(
		fsrInputSharedTextures[frameIndex]->resource.get(),
		0,
		0,
		0,
		0,
		a_sceneColor,
		0,
		&colorSourceBox);

	D3D11_TEXTURE2D_DESC outputDesc = inputDesc;
	outputDesc.Width = static_cast<UINT>(a_displaySize.x);
	outputDesc.Height = static_cast<UINT>(a_displaySize.y);
	outputDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
	EnsureSharedD3D12Texture(this, outputDesc, fsrOutputSharedTextures[frameIndex], fsrOutputD3D12[frameIndex], true);

	if (upscaleMethod == UpscaleMethod::kFSR) {
		if (auto* opaqueOnly = FidelityFX::GetSingleton()->colorOpaqueOnlyTexture.get(); opaqueOnly && opaqueOnly->resource) {
			D3D11_TEXTURE2D_DESC opaqueDesc{};
			opaqueOnly->resource->GetDesc(&opaqueDesc);
			opaqueDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
			opaqueDesc.MiscFlags = 0;
			EnsureSharedD3D12Texture(this, opaqueDesc, fsrOpaqueOnlySharedTextures[frameIndex], fsrOpaqueOnlyD3D12[frameIndex], false);
			context->CopyResource(fsrOpaqueOnlySharedTextures[frameIndex]->resource.get(), opaqueOnly->resource.get());
		}

		D3D11_TEXTURE2D_DESC reactiveDesc{};
		reactiveDesc.Width = static_cast<UINT>(a_renderSize.x);
		reactiveDesc.Height = static_cast<UINT>(a_renderSize.y);
		reactiveDesc.MipLevels = 1;
		reactiveDesc.ArraySize = 1;
		reactiveDesc.Format = DXGI_FORMAT_R8_UNORM;
		reactiveDesc.SampleDesc.Count = 1;
		reactiveDesc.Usage = D3D11_USAGE_DEFAULT;
		reactiveDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		EnsureSharedD3D12Texture(this, reactiveDesc, fsrReactiveMaskSharedTextures[frameIndex], fsrReactiveMaskD3D12[frameIndex], true);
		CopyPipboyMaskForSR(frameIndex, reactiveDesc.Width, reactiveDesc.Height);
	} else {
		pipboyMaskReady[frameIndex] = false;
	}

	if (!a_motionVectorTexture) {
		fsrD3D12InputsReady[frameIndex] = false;
		return false;
	}

	D3D11_TEXTURE2D_DESC motionVectorDesc{};
	a_motionVectorTexture->GetDesc(&motionVectorDesc);
	const auto motionVectorInputWidth = std::min<UINT>(motionVectorDesc.Width, static_cast<UINT>(a_renderSize.x));
	const auto motionVectorInputHeight = std::min<UINT>(motionVectorDesc.Height, static_cast<UINT>(a_renderSize.y));
	motionVectorDesc.Width = motionVectorInputWidth;
	motionVectorDesc.Height = motionVectorInputHeight;
	motionVectorDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
	motionVectorDesc.MiscFlags = 0;
	EnsureSharedD3D12Texture(this, motionVectorDesc, fsrMotionVectorSharedTextures[frameIndex], fsrMotionVectorD3D12[frameIndex], false);
	if (motionVectorDesc.Width == motionVectorInputWidth && motionVectorDesc.Height == motionVectorInputHeight) {
		const D3D11_BOX sourceBox{ 0, 0, 0, motionVectorInputWidth, motionVectorInputHeight, 1 };
		context->CopySubresourceRegion(fsrMotionVectorSharedTextures[frameIndex]->resource.get(), 0, 0, 0, 0, a_motionVectorTexture, 0, &sourceBox);
	}

	D3D11_TEXTURE2D_DESC depthDesc{};
	depthDesc.Width = static_cast<UINT>(a_renderSize.x);
	depthDesc.Height = static_cast<UINT>(a_renderSize.y);
	depthDesc.MipLevels = 1;
	depthDesc.ArraySize = 1;
	depthDesc.Format = DXGI_FORMAT_R32_FLOAT;
	depthDesc.SampleDesc.Count = 1;
	depthDesc.Usage = D3D11_USAGE_DEFAULT;
	depthDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
	EnsureSharedD3D12Texture(this, depthDesc, fsrDepthSharedTextures[frameIndex], fsrDepthD3D12[frameIndex], true);

	auto depthSRV = reinterpret_cast<ID3D11ShaderResourceView*>(rendererData->depthStencilTargets[Util::ResolveDepthStencilTarget(Util::DepthStencilTarget::kMain)].srViewDepth);
	if (usePatchedFrameGenerationBuffers) {
		const auto& patchedDepthDesc = frameGenerationDepthTexture->desc;
		const D3D11_BOX sourceBox{
			0,
			0,
			0,
			std::min<UINT>(patchedDepthDesc.Width, depthDesc.Width),
			std::min<UINT>(patchedDepthDesc.Height, depthDesc.Height),
			1
		};
		context->CopySubresourceRegion(
			fsrDepthSharedTextures[frameIndex]->resource.get(),
			0,
			0,
			0,
			0,
			frameGenerationDepthTexture->resource.get(),
			0,
			&sourceBox);
		if (patchedDepthDesc.Width >= depthDesc.Width && patchedDepthDesc.Height >= depthDesc.Height) {
			fsrDepthCaptureFrames[frameIndex] = static_cast<uint64_t>(gameViewport->frameCount) + 1;
		}
	}
	else if (depthSRV && fsrDepthSharedTextures[frameIndex]->uav) {
		UpdateAndBindUpscalingCB(context, a_displaySize, a_renderSize);

		ID3D11ShaderResourceView* views[] = { depthSRV };
		context->CSSetShaderResources(0, ARRAYSIZE(views), views);

		ID3D11UnorderedAccessView* uavs[] = { fsrDepthSharedTextures[frameIndex]->uav.get() };
		context->CSSetUnorderedAccessViews(0, ARRAYSIZE(uavs), uavs, nullptr);
		auto* depthShader = GetOverrideDepthCS();
		context->CSSetShader(depthShader, nullptr, 0);

		const auto dispatchX = static_cast<uint>(std::ceil(a_renderSize.x / 8.0f));
		const auto dispatchY = static_cast<uint>(std::ceil(a_renderSize.y / 8.0f));
		context->Dispatch(dispatchX, dispatchY, 1);
		ClearDLSSGComputeBindings(context);
		if (depthShader) {
			fsrDepthCaptureFrames[frameIndex] = static_cast<uint64_t>(gameViewport->frameCount) + 1;
		}
	}

	// NR is optional: a failed guide/constant preparation never disables SR.
	if (WantsDLSSNRForFrame()) {
		try {
			EnsureSharedD3D12Texture(this, outputDesc, dlssSharpenedSharedTextures[frameIndex], dlssSharpenedD3D12[frameIndex], true);
			if (CaptureRawSRGuides(frameIndex, a_renderSize, a_displaySize)) {
				CaptureNRGuides(frameIndex, a_renderSize, a_displaySize);
				if (!Streamline::GetSingleton()->UpdateConstants(a_jitter)) nrMotionReady[frameIndex] = false;
			}
		} catch (const std::exception& e) {
			nrMotionReady[frameIndex] = false;
			logger::warn("[NR] Optional shared-SR inputs unavailable: {}", e.what());
		}
	}
	fsrInputJitters[frameIndex] = a_jitter;
	fsrInputRenderSizes[frameIndex] = a_renderSize;
	fsrInputDisplaySizes[frameIndex] = a_displaySize;
	fsrD3D12InputsReady[frameIndex] =
		fsrInputD3D12[frameIndex] &&
		fsrOutputD3D12[frameIndex] &&
		fsrMotionVectorD3D12[frameIndex] &&
		fsrDepthD3D12[frameIndex];
	return fsrD3D12InputsReady[frameIndex];
}


bool Upscaling::IsNRSupported() const
{
	return Streamline::GetSingleton()->IsNRSupported(settings.dlssNRPosition == 1);
}

bool Upscaling::CaptureRawSRGuides(UINT frameIndex, float2 a_renderSize, float2)
{
	FrameTiming::CpuScope cpu("Upscaling.SRGuideCapture");
	FrameTiming::Gpu11Scope gpu("Upscaling.SRGuideCapture");
	auto* rendererData = RE::BSGraphics::GetRendererData();
	auto* context = reinterpret_cast<ID3D11DeviceContext*>(rendererData->context);
	auto* streamline = Streamline::GetSingleton();
	D3D11_TEXTURE2D_DESC sharedDepthDesc{};
	sharedDepthDesc.Width = static_cast<UINT>(a_renderSize.x);
	sharedDepthDesc.Height = static_cast<UINT>(a_renderSize.y);
	sharedDepthDesc.MipLevels = sharedDepthDesc.ArraySize = sharedDepthDesc.SampleDesc.Count = 1;
	sharedDepthDesc.Format = DXGI_FORMAT_R32_FLOAT;
	sharedDepthDesc.Usage = D3D11_USAGE_DEFAULT;
	sharedDepthDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
	auto* engineMotion = reinterpret_cast<ID3D11Texture2D*>(rendererData->renderTargets[Util::ResolveRenderTarget(Util::RenderTarget::kMotionVectors)].texture);
	auto* engineDepth = reinterpret_cast<ID3D11ShaderResourceView*>(rendererData->depthStencilTargets[Util::ResolveDepthStencilTarget(Util::DepthStencilTarget::kMain)].srViewDepth);
	auto* copyDepth = GetCopyDepthToFrameGenerationCS();
	D3D11_TEXTURE2D_DESC engineMotionDesc{};
	if (engineMotion) {
		engineMotion->GetDesc(&engineMotionDesc);
	}
	if (!engineMotion || !engineDepth || !copyDepth ||
		engineMotionDesc.Width < sharedDepthDesc.Width || engineMotionDesc.Height < sharedDepthDesc.Height ||
		engineMotionDesc.SampleDesc.Count != 1 || engineMotionDesc.ArraySize != 1) {
		streamline->RequestTemporalReset();
		return false;
	}
	auto rawMotionDesc = engineMotionDesc;
	rawMotionDesc.Width = sharedDepthDesc.Width;
	rawMotionDesc.Height = sharedDepthDesc.Height;
	rawMotionDesc.MipLevels = 1;
	rawMotionDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	rawMotionDesc.MiscFlags = 0;
	EnsureSharedD3D12Texture(this, rawMotionDesc, dlssMotionVectorSharedTextures[frameIndex], dlssMotionVectorD3D12[frameIndex], false);
	EnsureSharedD3D12Texture(this, sharedDepthDesc, dlssDepthSharedTextures[frameIndex], dlssDepthD3D12[frameIndex], true);
	const D3D11_BOX sourceBox{ 0, 0, 0, rawMotionDesc.Width, rawMotionDesc.Height, 1 };
	{
		FrameTiming::Gpu11Scope motion("Upscaling.SRMotionCopy");
		context->CopySubresourceRegion(dlssMotionVectorSharedTextures[frameIndex]->resource.get(), 0, 0, 0, 0, engineMotion, 0, &sourceBox);
	}
	FrameTiming::Gpu11Scope depth("Upscaling.SRDepthCopy");
	ID3D11ShaderResourceView* views[] = { engineDepth };
	ID3D11UnorderedAccessView* uavs[] = { dlssDepthSharedTextures[frameIndex]->uav.get() };
	context->CSSetShaderResources(0, ARRAYSIZE(views), views);
	context->CSSetUnorderedAccessViews(0, ARRAYSIZE(uavs), uavs, nullptr);
	context->CSSetShader(copyDepth, nullptr, 0);
	context->Dispatch((rawMotionDesc.Width + 7) / 8, (rawMotionDesc.Height + 7) / 8, 1);
	ClearDLSSGComputeBindings(context);
	return true;
}

void Upscaling::CaptureNRGuides(UINT slot, float2 renderSize, float2 displaySize)
{
	nrMotionReady[slot] = false;
	if (!WantsDLSSNRForFrame()) {
		nrMotionHistoryValid = false;
		return;
	}
	try {
		const bool afterSR = nrAfterSR[slot];
		EnsureNRGuideResources(static_cast<UINT>(afterSR ? displaySize.x : renderSize.x),
			static_cast<UINT>(afterSR ? displaySize.y : renderSize.y), afterSR);
		if (IsDLSSNRReady()) {
			FrameTiming::CpuScope cpu("Upscaling.NRGuideCapture");
			FrameTiming::Gpu11Scope gpu("Upscaling.NRGuideCapture");
			nrMotionReady[slot] = afterSR ?
				CaptureNRAfterSRGuides(slot, static_cast<UINT>(renderSize.x), static_cast<UINT>(renderSize.y), displaySize) :
				CaptureNRMotion(slot, static_cast<UINT>(renderSize.x), static_cast<UINT>(renderSize.y));
		}
	} catch (const std::exception& e) {
		nrMotionHistoryValid = false;
		logger::warn("[NR motion] Conversion unavailable; SR retains original inputs: {}", e.what());
	}
}

void Upscaling::EnsureNRGuideResources(UINT width, UINT height, bool afterSR)
{
	D3D11_TEXTURE2D_DESC motionDesc{};
	motionDesc.Width = width;
	motionDesc.Height = height;
	motionDesc.MipLevels = motionDesc.ArraySize = motionDesc.SampleDesc.Count = 1;
	motionDesc.Format = DXGI_FORMAT_R16G16_FLOAT;
	motionDesc.Usage = D3D11_USAGE_DEFAULT;
	motionDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
	motionDesc.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
	auto depthDesc = motionDesc;
	depthDesc.Format = DXGI_FORMAT_R32_FLOAT;
	std::array<bool, kDX12FrameCount> replaceMotion{}, replaceDepth{};
	bool changed = false;
	bool replacingLiveResource = false;
	for (size_t i = 0; i < kDX12FrameCount; ++i) {
		replaceMotion[i] = !nrMotionD3D12[i] || !SharedTextureMatches(nrMotionSharedTextures[i], motionDesc);
		replaceDepth[i] = afterSR && (!nrDepthD3D12[i] || !SharedTextureMatches(nrDepthSharedTextures[i], depthDesc));
		changed |= replaceMotion[i] || replaceDepth[i];
		replacingLiveResource |= (replaceMotion[i] && (nrMotionSharedTextures[i] || nrMotionD3D12[i])) ||
			(replaceDepth[i] && (nrDepthSharedTextures[i] || nrDepthD3D12[i]));
	}
	if (!changed) { return; }

	// Complete the entire slot set before permitting NR again. Lazy replacement
	// in CaptureNRMotion used to drain the GPU again on later slots, after the
	// new feature had already been created and evaluation had resumed.
	DeferNRUntilPresent(false);
	nrMotionReady.fill(false);
	nrMotionHistoryValid = false;
	if (replacingLiveResource && !DX12SwapChain::GetSingleton()->WaitForInteropIdle()) {
		DX::ThrowIfFailed(DXGI_ERROR_DEVICE_REMOVED);
	}
	for (size_t i = 0; i < kDX12FrameCount; ++i) {
		if (replaceMotion[i]) {
			nrMotionD3D12[i] = nullptr;
			nrMotionSharedTextures[i].reset();
		}
		if (replaceDepth[i]) {
			nrDepthD3D12[i] = nullptr;
			nrDepthSharedTextures[i].reset();
		}
	}
	for (size_t i = 0; i < kDX12FrameCount; ++i) {
		if (replaceMotion[i]) {
			EnsureSharedD3D12Texture(this, motionDesc, nrMotionSharedTextures[i], nrMotionD3D12[i], true, true);
		}
		if (replaceDepth[i]) {
			EnsureSharedD3D12Texture(this, depthDesc, nrDepthSharedTextures[i], nrDepthD3D12[i], true, true);
		}
	}
}

bool Upscaling::CaptureNRMotion(UINT slot, UINT width, UINT height)
{
	auto* data = RE::BSGraphics::GetRendererData();
	auto* context = reinterpret_cast<ID3D11DeviceContext*>(data->context);
	winrt::com_ptr<ID3D11Device> device;
	context->GetDevice(device.put());
	if (!nrMotionCS) {
		// Keep the tiny conversion embedded so a DLL-only update cannot leave
		// an old packaged shader silently producing uncorrected guides.
		constexpr char source[] = R"(
Texture2D<float2> engineMV : register(t0);
RWTexture2D<float2> nrMV : register(u0);
cbuffer Parameters : register(b0) { float2 extent; float2 jitterDelta; };
[numthreads(8,8,1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= (uint2)extent)) return;
    nrMV[id.xy] = engineMV.Load(int3(id.xy,0)) * extent + jitterDelta;
}
)";
		winrt::com_ptr<ID3DBlob> code, errors;
		if (FAILED(D3DCompile(source, sizeof(source) - 1, "NRMotion", nullptr, nullptr, "main", "cs_5_0",
			D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, code.put(), errors.put())) ||
			FAILED(device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, nrMotionCS.put()))) {
			logger::warn("[NR motion] Could not create conversion shader; NR skipped");
			return false;
		}
	}
	if (!nrMotionConstants) {
		D3D11_BUFFER_DESC desc{};
		desc.ByteWidth = 16;
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
		if (FAILED(device->CreateBuffer(&desc, nullptr, nrMotionConstants.put()))) { return false; }
	}
	EnsureTextureSRV(*dlssMotionVectorSharedTextures[slot]);

	const auto frame = Util::State_GetSingleton()->frameCount;
	const float2 size(static_cast<float>(width), static_cast<float>(height));
	const bool sameSize = nrMotionPreviousSize.x == size.x && nrMotionPreviousSize.y == size.y;
	if (!nrMotionHistoryValid || !sameSize || (frame != nrMotionPreviousFrame && frame != nrMotionPreviousFrame + 1u)) {
		nrMotionCurrentDelta = {};
		Streamline::GetSingleton()->RequestTemporalReset();
	} else if (frame != nrMotionPreviousFrame) {
		// Published SL jitter is -engine jitter. Previous minus current SL
		// jitter is therefore current minus previous engine jitter (pixels).
		nrMotionCurrentDelta = jitter - nrMotionPreviousJitter;
	}
	nrMotionPreviousFrame = frame;
	nrMotionPreviousSize = size;
	nrMotionPreviousJitter = jitter;
	nrMotionHistoryValid = true;
	nrMotionJitterDeltas[slot] = nrMotionCurrentDelta;
	const float constants[]{ size.x, size.y, nrMotionCurrentDelta.x, nrMotionCurrentDelta.y };
	context->UpdateSubresource(nrMotionConstants.get(), 0, nullptr, constants, 0, 0);
	winrt::com_ptr<ID3D11Buffer> previousCB;
	context->CSGetConstantBuffers(0, 1, previousCB.put());
	ID3D11Buffer* cb = nrMotionConstants.get();
	context->CSSetConstantBuffers(0, 1, &cb);
	ID3D11ShaderResourceView* srv = dlssMotionVectorSharedTextures[slot]->srv.get();
	ID3D11UnorderedAccessView* uav = nrMotionSharedTextures[slot]->uav.get();
	context->CSSetShaderResources(0, 1, &srv);
	context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
	context->CSSetShader(nrMotionCS.get(), nullptr, 0);
	context->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
	ClearDLSSGComputeBindings(context);
	cb = previousCB.get();
	context->CSSetConstantBuffers(0, 1, &cb);
	return true;
}

bool Upscaling::CaptureNRAfterSRGuides(UINT slot, UINT width, UINT height, float2 displaySize)
{
	auto* data = RE::BSGraphics::GetRendererData();
	auto* context = reinterpret_cast<ID3D11DeviceContext*>(data->context);
	winrt::com_ptr<ID3D11Device> device;
	context->GetDevice(device.put());
	if (!nrAfterMotionCS) {
		// Keep the tiny conversion embedded so a DLL-only update cannot leave
		// an old packaged shader silently producing uncorrected guides.
		constexpr char source[] = R"(
Texture2D<float2> engineMV : register(t0);
RWTexture2D<float2> nrMV : register(u0);
Texture2D<float> engineDepth : register(t1);
RWTexture2D<float> nrDepth : register(u1);
cbuffer Parameters : register(b0) {
    float2 extent; float2 outputExtent;
    float2 sampleOffset; float2 padding;
};
[numthreads(8,8,1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= (uint2)outputExtent)) return;
    // Raster features are displaced by -engine jitter (= SL jitter).
    // Read that raster position for each unjittered output pixel center.
    int2 p = clamp(int2(floor((id.xy + 0.5) * extent / outputExtent + sampleOffset)),
        int2(0,0), int2(extent) - 1);
    // Raw engine UV motion excludes sample jitter. Resolved color therefore
    // needs no previous-current jitter displacement, only display pixel scale.
    nrMV[id.xy] = engineMV.Load(int3(p,0)) * outputExtent;
    nrDepth[id.xy] = engineDepth.Load(int3(p,0));
}
)";
		winrt::com_ptr<ID3DBlob> code, errors;
		if (FAILED(D3DCompile(source, sizeof(source) - 1, "NRAfterSRGuides", nullptr, nullptr, "main", "cs_5_0",
			D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, code.put(), errors.put())) ||
			FAILED(device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, nrAfterMotionCS.put()))) {
			logger::warn("[NR motion] Could not create conversion shader; NR skipped");
			return false;
		}
	}
	if (!nrAfterMotionConstants) {
		D3D11_BUFFER_DESC desc{};
		desc.ByteWidth = 32;
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
		if (FAILED(device->CreateBuffer(&desc, nullptr, nrAfterMotionConstants.put()))) { return false; }
	}
	const float2 outputSize = displaySize;
	EnsureTextureSRV(*dlssDepthSharedTextures[slot]);
	EnsureTextureSRV(*dlssMotionVectorSharedTextures[slot]);

	const auto frame = Util::State_GetSingleton()->frameCount;
	const float2 size(static_cast<float>(width), static_cast<float>(height));
	const bool sameSize = nrMotionPreviousSize.x == size.x && nrMotionPreviousSize.y == size.y;
	if (!nrMotionHistoryValid || !sameSize || (frame != nrMotionPreviousFrame && frame != nrMotionPreviousFrame + 1u)) {
		nrMotionCurrentDelta = {};
		Streamline::GetSingleton()->RequestTemporalReset();
	} else if (frame != nrMotionPreviousFrame) {
		// Published SL jitter is -engine jitter. Previous minus current SL
		// jitter is therefore current minus previous engine jitter (pixels).
		nrMotionCurrentDelta = jitter - nrMotionPreviousJitter;
	}
	nrMotionPreviousFrame = frame;
	nrMotionPreviousSize = size;
	nrMotionPreviousJitter = jitter;
	nrMotionHistoryValid = true;
	nrMotionJitterDeltas[slot] = {};
	struct Constants {
		float2 extent, outputExtent, sampleOffset;
		float padding[2]{};
	};
	static_assert(sizeof(Constants) == 32);
	const Constants constants{ size, outputSize, float2(-jitter.x, -jitter.y) };
	context->UpdateSubresource(nrAfterMotionConstants.get(), 0, nullptr, &constants, 0, 0);
	winrt::com_ptr<ID3D11Buffer> previousCB;
	context->CSGetConstantBuffers(0, 1, previousCB.put());
	ID3D11Buffer* cb = nrAfterMotionConstants.get();
	context->CSSetConstantBuffers(0, 1, &cb);
	ID3D11ShaderResourceView* srvs[]{ dlssMotionVectorSharedTextures[slot]->srv.get(),
		dlssDepthSharedTextures[slot]->srv.get() };
	ID3D11UnorderedAccessView* uavs[]{ nrMotionSharedTextures[slot]->uav.get(),
		nrDepthSharedTextures[slot]->uav.get() };
	context->CSSetShaderResources(0, 2, srvs);
	context->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
	context->CSSetShader(nrAfterMotionCS.get(), nullptr, 0);
	context->Dispatch((static_cast<UINT>(outputSize.x) + 7) / 8, (static_cast<UINT>(outputSize.y) + 7) / 8, 1);
	// The shared helper clears slot 0 only; detach the added depth bindings
	// before either API consumes these resources.
	ID3D11ShaderResourceView* nullSRV = nullptr;
	ID3D11UnorderedAccessView* nullUAV = nullptr;
	context->CSSetShaderResources(1, 1, &nullSRV);
	context->CSSetUnorderedAccessViews(1, 1, &nullUAV, nullptr);
	ClearDLSSGComputeBindings(context);
	cb = previousCB.get();
	context->CSSetConstantBuffers(0, 1, &cb);
	return true;
}

void Upscaling::CaptureDLSSGInputs(int a_renderTargetIndex, ID3D11Texture2D* a_motionVectorTexture, float2 a_renderSize, float2 a_displaySize)
try
{
	// With SR off, the engine owns the scene until it draws its HUD. Sample
	// before borrowing any render targets and share only frames with motion.
	auto* dx12SwapChain = DX12SwapChain::GetSingleton();
	const auto frame = Util::State_GetSingleton()->frameCount;
	const auto nativeTurn = upscaleMethod == UpscaleMethod::kDisabled && settings.upscaleMethodPreference == 0 ?
		dx12SwapChain->SampleFrameWarp(frame) : std::nullopt;
	if (frame != Util::State_GetSingleton()->frameCount) return;
	// Invalidate this slot before any early return (including a guide mismatch).
	// A resource remaining alive does not mean it contains this frame's inputs.
	const auto captureIndex = dx12SwapChain->GetFrameIndex();
	if (captureIndex < dlssD3D12InputsReady.size()) {
		if (d3d12DLSSActive) {
			nrCapturedGeneration[captureIndex] = nrSettingsGeneration;
			nrEvaluatedGeneration[captureIndex] = 0;
			nrMotionReady[captureIndex] = false;
			nrAfterSR[captureIndex] = settings.dlssNRPosition == 1;
		}
		dlssDepthCaptureFrames[captureIndex] = 0;
		dlssD3D12InputsReady[captureIndex] = false;
		dlssgInputsReady[captureIndex] = false;
		externalFrameGenerationInputsReady[captureIndex] = false;
	}
	const bool useD3D12DLSS = d3d12DLSSActive && upscalingTexture;
	const bool useFrameGeneration = frameGenerationActive;
	const bool useFSRFrameGeneration = externalFrameGenerationActive;
	const bool captureFGGuides = useFrameGeneration || useFSRFrameGeneration;
	if (!captureFGGuides && !useD3D12DLSS && !nativeTurn) {
		return;
	}

	static auto rendererData = RE::BSGraphics::GetRendererData();
	auto context = reinterpret_cast<ID3D11DeviceContext*>(rendererData->context);
	auto streamline = Streamline::GetSingleton();

	auto frameBufferSRV = reinterpret_cast<ID3D11ShaderResourceView*>(rendererData->renderTargets[a_renderTargetIndex].srView);
	if (!frameBufferSRV) {
		logger::warn("[Upscaling] Cannot capture DLSS-G HUD-less RT{}: missing SRV", a_renderTargetIndex);
		return;
	}

	winrt::com_ptr<ID3D11Resource> frameBufferOwner;
	frameBufferSRV->GetResource(frameBufferOwner.put());
	auto* frameBufferResource = frameBufferOwner.get();
	if (!frameBufferResource) {
		return;
	}

	auto frameBufferTexture = static_cast<ID3D11Texture2D*>(frameBufferResource);
	D3D11_TEXTURE2D_DESC frameBufferDesc{};
	frameBufferTexture->GetDesc(&frameBufferDesc);

	if (a_displaySize.x <= 0.0f || a_displaySize.y <= 0.0f) {
		a_displaySize = { static_cast<float>(frameBufferDesc.Width), static_cast<float>(frameBufferDesc.Height) };
	}

	if (a_renderSize.x <= 0.0f || a_renderSize.y <= 0.0f) {
		a_renderSize = { a_displaySize.x * originalDynamicWidthRatio, a_displaySize.y * originalDynamicHeightRatio };
	}

	auto depthTexture = reinterpret_cast<ID3D11Texture2D*>(rendererData->depthStencilTargets[Util::ResolveDepthStencilTarget(Util::DepthStencilTarget::kMain)].texture);
	auto motionVectorTexture = a_motionVectorTexture ? a_motionVectorTexture : reinterpret_cast<ID3D11Texture2D*>(rendererData->renderTargets[Util::ResolveRenderTarget(Util::RenderTarget::kMotionVectors)].texture);
	static auto gameViewport = Util::State_GetSingleton();
	const bool usePatchedFrameGenerationBuffers =
		captureFGGuides && frameGenerationBuffersReady &&
		frameGenerationBuffersFrame == gameViewport->frameCount &&
		frameGenerationMotionVectorTexture &&
		frameGenerationMotionVectorTexture->resource &&
		frameGenerationDepthTexture &&
		frameGenerationDepthTexture->resource;
	if (usePatchedFrameGenerationBuffers) {
		motionVectorTexture = frameGenerationMotionVectorTexture->resource.get();
	}

	D3D11_TEXTURE2D_DESC motionVectorDesc{};
	if (motionVectorTexture) {
		motionVectorTexture->GetDesc(&motionVectorDesc);
	}

	D3D11_TEXTURE2D_DESC depthDesc{};
	if (depthTexture) {
		depthTexture->GetDesc(&depthDesc);
	}
	if (ENBRenderDomain::Get().Active()) {
		const auto& domain = ENBRenderDomain::Get();
		const bool needsMotion = useD3D12DLSS || captureFGGuides;
		const bool matchingGuides = (!needsMotion || (motionVectorDesc.Width == domain.Width() &&
			motionVectorDesc.Height == domain.Height())) && depthDesc.Width == domain.Width() && depthDesc.Height == domain.Height();
		if (!matchingGuides) {
			static bool loggedGuideMismatch = false;
			if (!loggedGuideMismatch) {
				logger::error("[ENB domain] Depth/motion allocations do not match scene {}x{}; temporal evaluation skipped", domain.Width(), domain.Height());
				loggedGuideMismatch = true;
			}
			return;
		}
	}

	if (useD3D12DLSS && (motionVectorDesc.Width < static_cast<UINT>(a_renderSize.x) ||
		motionVectorDesc.Height < static_cast<UINT>(a_renderSize.y) ||
		depthDesc.Width < static_cast<UINT>(a_renderSize.x) || depthDesc.Height < static_cast<UINT>(a_renderSize.y))) {
		// Cropping color to a smaller guide changes the effective SR scale and
		// invalidates MV/jitter normalization. Reject instead of silently cropping.
		logger::warn("[Upscaling] DLSS guides do not cover the current render extent");
		streamline->RequestTemporalReset();
		return;
	}

	context->OMSetRenderTargets(0, nullptr, nullptr);

	if (dx12SwapChain->IsReady()) {
		if (!motionVectorTexture && (useD3D12DLSS || captureFGGuides)) {
			return;
		}

		const auto frameIndex = dx12SwapChain->GetFrameIndex();
		if (frameIndex >= dlssgInputsReady.size()) {
			return;
		}
		dlssgInputsReady[frameIndex] = false;
		externalFrameGenerationInputsReady[frameIndex] = false;
		dlssD3D12InputsReady[frameIndex] = false;
		dlssD3D12Sharpened[frameIndex] = false;
		dlssD3D12TransparencyMaskReady[frameIndex] = false;
		dlssD3D12PresentFinal[frameIndex] = nullptr;
		const bool reuseFSRResourcesForFrameGeneration =
			(useFSRFrameGeneration || (ENBRenderDomain::Get().Active() && useFrameGeneration)) &&
			IsSharedTemporalSR(upscaleMethod) &&
			frameIndex < fsrD3D12InputsReady.size() &&
			fsrD3D12InputsReady[frameIndex] &&
			fsrOutputD3D12[frameIndex] &&
			fsrMotionVectorD3D12[frameIndex] &&
			fsrDepthD3D12[frameIndex];
		// SR uses raw engine guides. DLSS-G needs its own first-person-corrected
		// guides even when the final scene color comes from the SR output.
		const bool borrowFGGuides = reuseFSRResourcesForFrameGeneration && !useFrameGeneration;
		if ((useD3D12DLSS || !borrowFGGuides) &&
			!dx12SwapChain->WaitForFrameSlot(frameIndex, useD3D12DLSS)) {
			return;
		}
		if (useD3D12DLSS) {
			auto dlssInputDesc = upscalingTexture->desc;
			dlssInputDesc.Width = std::min<UINT>(
				dlssInputDesc.Width,
				std::max(1u, static_cast<UINT>(a_renderSize.x)));
			dlssInputDesc.Height = std::min<UINT>(
				dlssInputDesc.Height,
				std::max(1u, static_cast<UINT>(a_renderSize.y)));
			dlssInputDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
			dlssInputDesc.MiscFlags = 0;
			EnsureSharedD3D12Texture(this, dlssInputDesc, dlssInputSharedTextures[frameIndex], dlssInputD3D12[frameIndex], false);
			const D3D11_BOX colorSourceBox{
				0, 0, 0,
				dlssInputDesc.Width,
				dlssInputDesc.Height,
				1
			};
			{
				FrameTiming::Gpu11Scope color("Upscaling.SRColorCopy");
				context->CopySubresourceRegion(dlssInputSharedTextures[frameIndex]->resource.get(),
					0, 0, 0, 0, frameBufferTexture, 0, &colorSourceBox);
			}

			if (settings.sharpness > 0.0f || WantsDLSSNRForFrame()) {
				auto sharpenedDesc = frameBufferDesc;
				sharpenedDesc.Width = static_cast<UINT>(a_displaySize.x);
				sharpenedDesc.Height = static_cast<UINT>(a_displaySize.y);
				sharpenedDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
				sharpenedDesc.MiscFlags = 0;
				try {
					EnsureSharedD3D12Texture(this, sharpenedDesc, dlssSharpenedSharedTextures[frameIndex], dlssSharpenedD3D12[frameIndex], true);
				} catch (const std::exception& e) {
					// Optional NR/sharpening must not turn memory pressure into
					// a failure of otherwise valid DLSS SR inputs.
					logger::warn("[NR] Optional DLSS output unavailable; retaining base SR: {}", e.what());
				}
			}

			// The opaque snapshot is pre-imagespace HDR; this input is post-
			// imagespace LDR (and may include ENB grading). Their difference is
			// not a transparency mask. Leave optional hints absent rather than
			// treating tonemapping/exposure changes as transparent geometry.
			dlssD3D12TransparencyMaskReady[frameIndex] = false;
			CopyPipboyMaskForSR(frameIndex, static_cast<UINT>(a_renderSize.x), static_cast<UINT>(a_renderSize.y));
		} else {
			dlssD3D12InputsReady[frameIndex] = false;
			dlssD3D12TransparencyMaskReady[frameIndex] = false;
		}

		// The pre/post-alpha hook surrounds the first-person accumulator's
		// RenderAlphaGeometry call. Its difference is 3D scene content in the
		// render-resolution domain, not display-space UI. Keep using it to repair
		// motion/depth, but never remove it from HUD-less color or tag it for UI
		// recomposition: doing so produces a reduced duplicate at the upper-left.
		auto borrowFSRResource = [this](std::unique_ptr<Texture2D>& a_ownedTexture,
									   winrt::com_ptr<ID3D12Resource>& a_resource, ID3D12Resource* a_fsrResource) {
			if (a_ownedTexture) {
				RetireSharedD3D12Texture(a_ownedTexture, a_resource, true);
			}
			// FSR owns the borrowed allocation and fences its retirement.
			a_resource.copy_from(a_fsrResource);
		};
		if (reuseFSRResourcesForFrameGeneration && !useD3D12DLSS) {
			borrowFSRResource(dlssgHUDLessSharedTextures[frameIndex], dlssgHUDLessD3D12[frameIndex], fsrOutputD3D12[frameIndex].get());
		} else {
			auto hudlessDesc = frameBufferDesc;
			hudlessDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
			if (useD3D12DLSS) {
				hudlessDesc.Width = static_cast<UINT>(a_displaySize.x);
				hudlessDesc.Height = static_cast<UINT>(a_displaySize.y);
				hudlessDesc.BindFlags |= D3D11_BIND_UNORDERED_ACCESS;
			}
			hudlessDesc.MiscFlags = 0;
			EnsureSharedD3D12Texture(this, hudlessDesc, dlssgHUDLessSharedTextures[frameIndex], dlssgHUDLessD3D12[frameIndex], false);
			// DLSS writes the complete display-sized output before this resource is
			// consumed by present or frame generation. Initializing it from D3D11 is
			// a redundant full-resolution copy on the SR path.
			if (!useD3D12DLSS) {
				context->CopyResource(dlssgHUDLessSharedTextures[frameIndex]->resource.get(), frameBufferTexture);
			}
		}

		auto sharedMotionVectorDesc = motionVectorDesc;
		const auto motionVectorInputWidth = std::min<UINT>(motionVectorDesc.Width, static_cast<UINT>(a_renderSize.x));
		const auto motionVectorInputHeight = std::min<UINT>(motionVectorDesc.Height, static_cast<UINT>(a_renderSize.y));
		sharedMotionVectorDesc.Width = motionVectorInputWidth;
		sharedMotionVectorDesc.Height = motionVectorInputHeight;
		sharedMotionVectorDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
		sharedMotionVectorDesc.MiscFlags = 0;
		D3D11_TEXTURE2D_DESC sharedDepthDesc{};
		sharedDepthDesc.Width = static_cast<UINT>(a_renderSize.x);
		sharedDepthDesc.Height = static_cast<UINT>(a_renderSize.y);
		sharedDepthDesc.MipLevels = 1;
		sharedDepthDesc.ArraySize = 1;
		sharedDepthDesc.Format = DXGI_FORMAT_R32_FLOAT;
		sharedDepthDesc.SampleDesc.Count = 1;
		sharedDepthDesc.Usage = D3D11_USAGE_DEFAULT;
		sharedDepthDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		if (captureFGGuides || nativeTurn) {
			FrameTiming::CpuScope cpu("Upscaling.FGGuideCapture");
			FrameTiming::Gpu11Scope gpu("Upscaling.FGGuideCapture");
			if (borrowFGGuides) {
				borrowFSRResource(dlssgMotionVectorSharedTextures[frameIndex], dlssgMotionVectorD3D12[frameIndex], fsrMotionVectorD3D12[frameIndex].get());
			} else if (captureFGGuides) {
				EnsureSharedD3D12Texture(this, sharedMotionVectorDesc, dlssgMotionVectorSharedTextures[frameIndex], dlssgMotionVectorD3D12[frameIndex], false);
				if (motionVectorDesc.Width == sharedMotionVectorDesc.Width && motionVectorDesc.Height == sharedMotionVectorDesc.Height) {
					context->CopyResource(dlssgMotionVectorSharedTextures[frameIndex]->resource.get(), motionVectorTexture);
				} else {
					const D3D11_BOX sourceBox{ 0, 0, 0, sharedMotionVectorDesc.Width, sharedMotionVectorDesc.Height, 1 };
					context->CopySubresourceRegion(dlssgMotionVectorSharedTextures[frameIndex]->resource.get(), 0, 0, 0, 0, motionVectorTexture, 0, &sourceBox);
				}
			}

			if (borrowFGGuides) {
				borrowFSRResource(dlssgDepthSharedTextures[frameIndex], dlssgDepthD3D12[frameIndex], fsrDepthD3D12[frameIndex].get());
				dlssDepthCaptureFrames[frameIndex] = fsrDepthCaptureFrames[frameIndex];
			} else {
				EnsureSharedD3D12Texture(this, sharedDepthDesc, dlssgDepthSharedTextures[frameIndex], dlssgDepthD3D12[frameIndex], true);

				auto depthSRV = reinterpret_cast<ID3D11ShaderResourceView*>(rendererData->depthStencilTargets[Util::ResolveDepthStencilTarget(Util::DepthStencilTarget::kMain)].srViewDepth);
				if (usePatchedFrameGenerationBuffers) {
					const auto& patchedDepthDesc = frameGenerationDepthTexture->desc;
					const D3D11_BOX sourceBox{
						0,
						0,
						0,
						std::min<UINT>(patchedDepthDesc.Width, sharedDepthDesc.Width),
						std::min<UINT>(patchedDepthDesc.Height, sharedDepthDesc.Height),
						1
					};
					context->CopySubresourceRegion(
						dlssgDepthSharedTextures[frameIndex]->resource.get(),
						0,
						0,
						0,
						0,
						frameGenerationDepthTexture->resource.get(),
						0,
						&sourceBox);
					if (patchedDepthDesc.Width >= sharedDepthDesc.Width && patchedDepthDesc.Height >= sharedDepthDesc.Height) {
						dlssDepthCaptureFrames[frameIndex] = static_cast<uint64_t>(gameViewport->frameCount) + 1;
					}
				}
				else if (depthSRV && dlssgDepthSharedTextures[frameIndex]->uav) {
					UpdateAndBindUpscalingCB(context, a_displaySize, a_renderSize);

					ID3D11ShaderResourceView* views[] = { depthSRV };
					context->CSSetShaderResources(0, ARRAYSIZE(views), views);

					ID3D11UnorderedAccessView* uavs[] = { dlssgDepthSharedTextures[frameIndex]->uav.get() };
					context->CSSetUnorderedAccessViews(0, ARRAYSIZE(uavs), uavs, nullptr);
					auto* depthShader = GetOverrideDepthCS();
					context->CSSetShader(depthShader, nullptr, 0);

					const auto dispatchX = static_cast<uint>(std::ceil(a_renderSize.x / 8.0f));
					const auto dispatchY = static_cast<uint>(std::ceil(a_renderSize.y / 8.0f));
					context->Dispatch(dispatchX, dispatchY, 1);
					ClearDLSSGComputeBindings(context);
					if (depthShader) {
						dlssDepthCaptureFrames[frameIndex] = static_cast<uint64_t>(gameViewport->frameCount) + 1;
					}
				}
			}

			if (useD3D12DLSS && dlssDepthCaptureFrames[frameIndex] != static_cast<uint64_t>(gameViewport->frameCount) + 1) {
				logger::warn("[Upscaling] DLSS rejected stale/incomplete depth capture");
				streamline->RequestTemporalReset();
				return;
			}
		}

		if (nativeTurn) {
			if (dlssDepthCaptureFrames[frameIndex] == static_cast<uint64_t>(frame) + 1 &&
				dx12SwapChain->EvaluateD3D12WorkForCurrentFrame(false, false, false, true, &*nativeTurn).warped) {
				context->CopyResource(frameBufferResource, dlssgHUDLessSharedTextures[frameIndex]->resource.get());
			}
			if (!captureFGGuides) return;
		}
		if (useD3D12DLSS) {
			if (!CaptureRawSRGuides(frameIndex, a_renderSize, a_displaySize)) return;
			dlssDepthCaptureFrames[frameIndex] = static_cast<uint64_t>(gameViewport->frameCount) + 1;
			CaptureNRGuides(frameIndex, a_renderSize, a_displaySize);
			// NR has already consumed engine motion. Only SR uses this correction.
			PatchDLSSAlphaMotion(frameIndex);
		}

		bool useDLSSGThisFrame = useFrameGeneration;
		if (useDLSSGThisFrame) {
			streamline->UpdateReflex(settings.reflexMode, true);
			if (!streamline->UpdateConstants(jitter)) {
				ReportFeatureRequestFailure(FeatureRequest::kDLSSG, "Streamline common constants");
				useDLSSGThisFrame = false;
			}
		}
		if (useD3D12DLSS && !useDLSSGThisFrame) {
			streamline->UpdateReflex(settings.reflexMode, false);
			if (!streamline->UpdateConstants(jitter)) {
				ReportFeatureRequestFailure(FeatureRequest::kDLSS, "Streamline SR common constants");
				return;
			}
		} else if (!useD3D12DLSS && useFrameGeneration && !useDLSSGThisFrame) {
			return;
		}
		const auto dlssgInputSize = captureFGGuides ?
			float2(static_cast<float>(sharedMotionVectorDesc.Width), static_cast<float>(sharedMotionVectorDesc.Height)) : a_renderSize;
		if (useDLSSGThisFrame) {
			const auto hudlessFormat = dlssgHUDLessD3D12[frameIndex] ? dlssgHUDLessD3D12[frameIndex]->GetDesc().Format : DXGI_FORMAT_UNKNOWN;
			if (!streamline->UpdateDLSSG(true, settings.frameGenerationMode, settings.dlssgGeneratedFrames + 1, settings.dynamicMFGEnabled != 0, settings.dynamicMFGTargetFPS, dlssgInputSize, a_displaySize, hudlessFormat, sharedMotionVectorDesc.Format, sharedDepthDesc.Format, DXGI_FORMAT_UNKNOWN)) {
				ReportFeatureRequestFailure(FeatureRequest::kDLSSG, "DLSS-G options");
				useDLSSGThisFrame = false;
				if (!useD3D12DLSS) {
					return;
				}
			} else {
				useDLSSGThisFrame = streamline->dlssgActive && !streamline->HasPendingDLSSGDisable();
			}
		}

		static uint64_t externalFrameGenerationFrameID = 0;
		dlssgInputRenderSizes[frameIndex] = dlssgInputSize;
		dlssgInputDisplaySizes[frameIndex] = a_displaySize;
		dlssgInputFrameTokenIndices[frameIndex] = streamline->GetCurrentFrameTokenIndex();
		dlssgInputsReady[frameIndex] = useDLSSGThisFrame;
		externalFrameGenerationInputsReady[frameIndex] = useFSRFrameGeneration;
		externalFrameGenerationCaptureFrames[frameIndex] = gameViewport->frameCount;
		externalFrameGenerationColorFormats[frameIndex] = frameBufferDesc.Format;
		externalFrameGenerationFrameIDs[frameIndex] = externalFrameGenerationFrameID++;
		dlssD3D12InputsReady[frameIndex] = useD3D12DLSS;
		dlssD3D12ColorFormats[frameIndex] = frameBufferDesc.Format;

		return;
	}

	auto hudlessDesc = frameBufferDesc;
	hudlessDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
	hudlessDesc.CPUAccessFlags = 0;
	hudlessDesc.MiscFlags = 0;
	EnsureTexture2D(hudlessDesc, dlssgHUDLessTexture, false, false);

	context->CopyResource(dlssgHUDLessTexture->resource.get(), frameBufferResource);

	streamline->UpdateReflex(settings.reflexMode, true);
	if (!streamline->UpdateConstants(jitter)) {
		ReportFeatureRequestFailure(FeatureRequest::kDLSSG, "Streamline common constants");
		return;
	}
	if (!streamline->UpdateDLSSG(true, settings.frameGenerationMode, settings.dlssgGeneratedFrames + 1, settings.dynamicMFGEnabled != 0, settings.dynamicMFGTargetFPS, a_renderSize, a_displaySize, frameBufferDesc.Format, motionVectorDesc.Format, depthDesc.Format)) {
		ReportFeatureRequestFailure(FeatureRequest::kDLSSG, "DLSS-G options");
		return;
	}
	streamline->TagDLSSGResources(dlssgHUDLessTexture->resource.get(), motionVectorTexture, depthTexture, a_renderSize, a_displaySize);
} catch (const std::exception& e) {
	// Both the SR hook and the native scene hook can allocate shared inputs.
	if (d3d12DLSSActive) {
		ReportFeatureRequestFailure(FeatureRequest::kDLSS, e.what());
	} else if (frameGenerationActive) {
		ReportFeatureRequestFailure(FeatureRequest::kDLSSG, e.what());
	} else if (externalFrameGenerationActive) {
		ReportFeatureRequestFailure(FeatureRequest::kFSRFrameGeneration, e.what());
	} else {
		logger::warn("[Reflex 2] Native scene capture failed ({}). Keeping the original scene", e.what());
		DX12SwapChain::GetSingleton()->DisableFrameWarp();
	}
}

bool Upscaling::EvaluateD3D12DLSS(ID3D12GraphicsCommandList* a_commandList, uint32_t a_frameIndex)
{
	if (a_frameIndex >= dlssD3D12InputsReady.size() || !dlssD3D12InputsReady[a_frameIndex]) {
		logger::warn(
			"[Upscaling] D3D12 DLSS evaluate skipped frameIndex={} ready={} commandList={}",
			a_frameIndex,
			a_frameIndex < dlssD3D12InputsReady.size() ? dlssD3D12InputsReady[a_frameIndex] : false,
			static_cast<void*>(a_commandList));
		return false;
	}

	auto* dlssInput = dlssInputD3D12[a_frameIndex].get();
	auto* dlssOutput = dlssgHUDLessD3D12[a_frameIndex].get();
	auto* dlssSharpenedOutput = dlssSharpenedD3D12[a_frameIndex].get();
	auto* motionVectors = dlssMotionVectorD3D12[a_frameIndex].get();
	auto* depth = dlssDepthD3D12[a_frameIndex].get();
	auto* animatedTextureMask = pipboyMaskReady[a_frameIndex] ? pipboyMaskD3D12[a_frameIndex].get() : nullptr;
	if (!dlssInput || !dlssOutput || !motionVectors || !depth || !a_commandList) {
		logger::warn(
			"[Upscaling] D3D12 DLSS inputs missing frameIndex={} input={} output={} mvec={} depth={} commandList={} pipboyMaskReady={} animatedTexture={} tokenIndex={} render={}x{} display={}x{} formats color={} mvec={} depth={}",
			a_frameIndex,
			static_cast<void*>(dlssInput),
			static_cast<void*>(dlssOutput),
			static_cast<void*>(motionVectors),
			static_cast<void*>(depth),
			static_cast<void*>(a_commandList),
			pipboyMaskReady[a_frameIndex],
			static_cast<void*>(animatedTextureMask),
			dlssgInputFrameTokenIndices[a_frameIndex],
			dlssgInputRenderSizes[a_frameIndex].x,
			dlssgInputRenderSizes[a_frameIndex].y,
			dlssgInputDisplaySizes[a_frameIndex].x,
			dlssgInputDisplaySizes[a_frameIndex].y,
			magic_enum::enum_name(dlssD3D12ColorFormats[a_frameIndex]),
			magic_enum::enum_name(dlssD3D12MotionVectorFormats[a_frameIndex]),
			magic_enum::enum_name(dlssD3D12DepthFormats[a_frameIndex]));
		ReportFeatureRequestFailure(FeatureRequest::kDLSS, "D3D12 DLSS inputs");
		return false;
	}

	auto streamline = Streamline::GetSingleton();
	const auto frameIndex = dlssgInputFrameTokenIndices[a_frameIndex];
	auto* frameToken = streamline->GetFrameTokenForFrame(frameIndex);
	if (!frameToken) {
		logger::warn(
			"[Upscaling] D3D12 DLSS frame token missing frameIndex={} requestedTokenIndex={} input={} output={} mvec={} depth={} render={}x{} display={}x{}",
			a_frameIndex,
			frameIndex,
			static_cast<void*>(dlssInput),
			static_cast<void*>(dlssOutput),
			static_cast<void*>(motionVectors),
			static_cast<void*>(depth),
			dlssgInputRenderSizes[a_frameIndex].x,
			dlssgInputRenderSizes[a_frameIndex].y,
			dlssgInputDisplaySizes[a_frameIndex].x,
			dlssgInputDisplaySizes[a_frameIndex].y);
		ReportFeatureRequestFailure(FeatureRequest::kDLSS, "D3D12 DLSS frame token");
		return false;
	}

	const bool useSharpenedOutput = settings.sharpness > 0.0f && dlssSharpenedOutput;
	const bool useNeuralOutput = IsDLSSNRReady() && dlssSharpenedOutput;
	sl::DLSSNROptions dlssNROptions{};
	dlssNROptions.mode = IsDLSSNRReady() ? sl::DLSSNRMode::eOn : sl::DLSSNRMode::eOff;
	dlssNROptions.performanceMode = nvngx::dlss_nr::kNativePerformanceMode;
	dlssNROptions.preset = settings.dlssNRPreset;
	dlssNROptions.style = settings.dlssNRStyle;
	dlssNROptions.intensity = settings.dlssNRIntensity;
	dlssNROptions.localToneStrength = settings.dlssNRLocalToneStrength;
	dlssNROptions.localStructureStrength = settings.dlssNRLocalStructureStrength;
	dlssNROptions.useAutoMask = settings.dlssNRUseAutoMask != 0 ? sl::Boolean::eTrue : sl::Boolean::eFalse;
	dlssNROptions.skinStructureStrength = settings.dlssNRSkinStructureStrength;
	const auto succeeded = Streamline::GetSingleton()->UpscaleD3D12(
		dlssInput,
		dlssOutput,
		useSharpenedOutput || useNeuralOutput ? dlssSharpenedOutput : nullptr,
		motionVectors,
		depth,
		animatedTextureMask,
		a_commandList,
		frameToken,
		dlssgInputRenderSizes[a_frameIndex],
		dlssgInputDisplaySizes[a_frameIndex],
		dlssD3D12ColorFormats[a_frameIndex],
		dlssD3D12MotionVectorFormats[a_frameIndex],
		dlssD3D12DepthFormats[a_frameIndex],
		GetEffectiveQualityMode(UpscaleMethod::kDLSS, settings.qualityMode),
		settings.sharpness,
		settings.dlssModelPreset,
		settings.dlssNRPassCount,
		nrMotionReady[a_frameIndex] ? nrMotionD3D12[a_frameIndex].get() : nullptr,
		nrMotionJitterDeltas[a_frameIndex],
		nrAfterSR[a_frameIndex],
		nrMotionReady[a_frameIndex] ? nrDepthD3D12[a_frameIndex].get() : nullptr,
		dlssNROptions,
		&dlssD3D12Sharpened[a_frameIndex]);
	if (succeeded && useSharpenedOutput && !dlssD3D12Sharpened[a_frameIndex]) {
		D3D12_RESOURCE_BARRIER beforeCopy[] = {
			CD3DX12_RESOURCE_BARRIER::Transition(dlssOutput, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE),
			CD3DX12_RESOURCE_BARRIER::Transition(dlssSharpenedOutput, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST)
		};
		a_commandList->ResourceBarrier(static_cast<UINT>(std::size(beforeCopy)), beforeCopy);
		a_commandList->CopyResource(dlssSharpenedOutput, dlssOutput);
		D3D12_RESOURCE_BARRIER afterCopy[] = {
			CD3DX12_RESOURCE_BARRIER::Transition(dlssOutput, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON),
			CD3DX12_RESOURCE_BARRIER::Transition(dlssSharpenedOutput, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON)
		};
		a_commandList->ResourceBarrier(static_cast<UINT>(std::size(afterCopy)), afterCopy);
		dlssD3D12Sharpened[a_frameIndex] = true;
	}

	dlssD3D12InputsReady[a_frameIndex] = false;
	dlssD3D12TransparencyMaskReady[a_frameIndex] = false;
	if (succeeded) {
		nrEvaluatedGeneration[a_frameIndex] = nrCapturedGeneration[a_frameIndex];
		ClearFeatureRequestFailure(FeatureRequest::kDLSS);
	} else {
		logger::warn(
			"[Upscaling] D3D12 DLSS evaluate returned false frameIndex={} token={} input={} output={} mvec={} depth={} animatedTexture={} render={}x{} display={}x{} formats color={} mvec={} depth={}",
			a_frameIndex,
			static_cast<uint32_t>(*frameToken),
			static_cast<void*>(dlssInput),
			static_cast<void*>(dlssOutput),
			static_cast<void*>(motionVectors),
			static_cast<void*>(depth),
			static_cast<void*>(animatedTextureMask),
			dlssgInputRenderSizes[a_frameIndex].x,
			dlssgInputRenderSizes[a_frameIndex].y,
			dlssgInputDisplaySizes[a_frameIndex].x,
			dlssgInputDisplaySizes[a_frameIndex].y,
			magic_enum::enum_name(dlssD3D12ColorFormats[a_frameIndex]),
			magic_enum::enum_name(dlssD3D12MotionVectorFormats[a_frameIndex]),
			magic_enum::enum_name(dlssD3D12DepthFormats[a_frameIndex]));
		ReportFeatureRequestFailure(FeatureRequest::kDLSS, "D3D12 DLSS evaluate");
	}
	return succeeded;
}

bool Upscaling::PrepareD3D12TemporalSR(uint32_t frame)
{
	if (upscaleMethod != UpscaleMethod::kXeSS) return true;
	if (IsFeatureRequestBlocked(FeatureRequest::kFSR)) return false;
	auto* output = frame < fsrOutputD3D12.size() ? fsrOutputD3D12[frame].get() : nullptr;
	auto* device = DX12SwapChain::GetSingleton()->GetD3D12Device();
	if (!output || !device || !output->GetDesc().Width || !output->GetDesc().Height) {
		ReportFeatureRequestFailure(FeatureRequest::kFSR, "XeSS SR inputs unavailable");
		return false;
	}
	const auto desc = output->GetDesc();
	auto* xess = XeSS::GetSingleton();
	if (xess->PrepareSR(device, static_cast<UINT>(desc.Width), desc.Height, GetEffectiveQualityMode(upscaleMethod, settings.qualityMode), desc.Format)) return true;
	ReportFeatureRequestFailure(FeatureRequest::kFSR, "XeSS SR initialization", !xess->SRFailureRequiresConfigurationChange());
	return false;
}

bool Upscaling::EvaluateD3D12FSR(ID3D12GraphicsCommandList* a_commandList, uint32_t a_frameIndex)
{
	if (a_frameIndex >= fsrD3D12InputsReady.size() || !fsrD3D12InputsReady[a_frameIndex]) return false;
	auto* color = fsrInputD3D12[a_frameIndex].get();
	auto* output = fsrOutputD3D12[a_frameIndex].get();
	auto* scratch = dlssSharpenedD3D12[a_frameIndex].get();
	auto* streamline = Streamline::GetSingleton();
	const auto dispatchSR = [&](ID3D12Resource* input, ID3D12Resource* destination) {
		return DispatchSharedTemporalSR(a_commandList, a_frameIndex, input, destination);
	};
	bool succeeded = false;
	// Unsupported/disabled NR never makes FSR/XeSS depend on Streamline tokens.
	const bool commonNR = WantsDLSSNRForFrame() && color && output && scratch &&
		nrMotionReady[a_frameIndex] && dlssMotionVectorD3D12[a_frameIndex] && dlssDepthD3D12[a_frameIndex];
	auto* token = commonNR ? streamline->GetFrameTokenForFrame(streamline->GetCurrentFrameTokenIndex()) : nullptr;
	if (commonNR && token && streamline->ValidateConstantsForFrame(token)) {
		sl::DLSSNROptions dlssNROptions{};
		dlssNROptions.mode = IsDLSSNRReady() && nrMotionReady[a_frameIndex] ? sl::DLSSNRMode::eOn : sl::DLSSNRMode::eOff;
		dlssNROptions.performanceMode = nvngx::dlss_nr::kNativePerformanceMode;
		dlssNROptions.preset = settings.dlssNRPreset;
		dlssNROptions.style = settings.dlssNRStyle;
		dlssNROptions.intensity = settings.dlssNRIntensity;
		dlssNROptions.localToneStrength = settings.dlssNRLocalToneStrength;
		dlssNROptions.localStructureStrength = settings.dlssNRLocalStructureStrength;
		dlssNROptions.useAutoMask = settings.dlssNRUseAutoMask != 0 ? sl::Boolean::eTrue : sl::Boolean::eFalse;
		dlssNROptions.skinStructureStrength = settings.dlssNRSkinStructureStrength;

		// With after-SR NR the second pass can write the shared presentation
		// target directly. Keep the SR image in scratch for an NR failure.
		const bool nrWritesOutput = nrAfterSR[a_frameIndex] && dlssNROptions.mode == sl::DLSSNRMode::eOn;
		auto* firstOutput = nrWritesOutput ? scratch : output;
		auto* secondOutput = nrWritesOutput ? output : scratch;
		bool usedSecondOutput = false;
		succeeded = streamline->UpscaleD3D12(color, firstOutput, secondOutput,
			dlssMotionVectorD3D12[a_frameIndex].get(), dlssDepthD3D12[a_frameIndex].get(), nullptr,
			a_commandList, token, fsrInputRenderSizes[a_frameIndex], fsrInputDisplaySizes[a_frameIndex],
			color->GetDesc().Format, dlssMotionVectorD3D12[a_frameIndex]->GetDesc().Format,
			dlssDepthD3D12[a_frameIndex]->GetDesc().Format,
			GetEffectiveQualityMode(upscaleMethod, settings.qualityMode), 0.0f, settings.dlssModelPreset, settings.dlssNRPassCount,
			nrMotionD3D12[a_frameIndex].get(), nrMotionJitterDeltas[a_frameIndex], nrAfterSR[a_frameIndex],
			nrDepthD3D12[a_frameIndex].get(), dlssNROptions, &usedSecondOutput, dispatchSR);
		if (succeeded && (usedSecondOutput ? secondOutput : firstOutput) == scratch) {
			FrameTiming::Gpu12Scope copy(a_commandList, "NR.SharedOutputCopy");
			// Preserve the stable shared output consumed by both D3D11 and all FG
			// providers. No extra queue/fence; NR/SR/copy share this submission.
			D3D12_RESOURCE_BARRIER barriers[] = {
				CD3DX12_RESOURCE_BARRIER::Transition(scratch, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE),
				CD3DX12_RESOURCE_BARRIER::Transition(output, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST)
			};
			a_commandList->ResourceBarrier(2, barriers);
			a_commandList->CopyResource(output, scratch);
			for (auto& barrier : barriers) std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
			a_commandList->ResourceBarrier(2, barriers);
		}
	} else {
		if (WantsDLSSNRForFrame()) streamline->RequestTemporalReset();
		succeeded = dispatchSR(color, output);
	}
	fsrD3D12InputsReady[a_frameIndex] = false;
	if (succeeded) {
		nrEvaluatedGeneration[a_frameIndex] = nrCapturedGeneration[a_frameIndex];
		ClearFeatureRequestFailure(FeatureRequest::kFSR);
	} else {
		ReportFeatureRequestFailure(FeatureRequest::kFSR, "D3D12 temporal SR evaluate");
	}
	return succeeded;
}

bool Upscaling::DispatchSharedTemporalSR(ID3D12GraphicsCommandList* a_commandList, uint32_t a_frameIndex, ID3D12Resource* color, ID3D12Resource* output)
{
	if (a_frameIndex >= fsrD3D12InputsReady.size() || !fsrD3D12InputsReady[a_frameIndex]) {
		return false;
	}

	auto* motionVectors = fsrMotionVectorD3D12[a_frameIndex].get();
	auto* depth = fsrDepthD3D12[a_frameIndex].get();
	auto* opaqueOnly = fsrOpaqueOnlyD3D12[a_frameIndex].get();
	auto* reactiveMask = fsrReactiveMaskD3D12[a_frameIndex].get();
	auto* pipboyMask = pipboyMaskReady[a_frameIndex] ? pipboyMaskD3D12[a_frameIndex].get() : nullptr;
	if (!color || !output || !motionVectors || !depth || !a_commandList) {
		ReportFeatureRequestFailure(FeatureRequest::kFSR, "D3D12 FSR inputs");
		return false;
	}

	if (upscaleMethod == UpscaleMethod::kXeSS) {
		FrameTiming::Gpu12Scope gpu(a_commandList, "SR.XeSS");
		const auto read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
		D3D12_RESOURCE_BARRIER barriers[] = {
			CD3DX12_RESOURCE_BARRIER::Transition(color, D3D12_RESOURCE_STATE_COMMON, read),
			CD3DX12_RESOURCE_BARRIER::Transition(motionVectors, D3D12_RESOURCE_STATE_COMMON, read),
			CD3DX12_RESOURCE_BARRIER::Transition(depth, D3D12_RESOURCE_STATE_COMMON, read),
			CD3DX12_RESOURCE_BARRIER::Transition(output, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
		};
		a_commandList->ResourceBarrier(4, barriers);
		const bool ok = XeSS::GetSingleton()->Upscale(a_commandList, color, output, motionVectors, depth,
			fsrInputJitters[a_frameIndex], fsrInputRenderSizes[a_frameIndex]);
		for (auto& barrier : barriers) std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
		a_commandList->ResourceBarrier(4, barriers);
		return ok;
	}

	FrameTiming::Gpu12Scope gpu(a_commandList, "SR.FSR");
	const auto shaderReadState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
	D3D12_RESOURCE_BARRIER beforeDispatch[6]{};
	UINT beforeDispatchCount = 0;
	beforeDispatch[beforeDispatchCount++] = CD3DX12_RESOURCE_BARRIER::Transition(color, D3D12_RESOURCE_STATE_COMMON, shaderReadState);
	beforeDispatch[beforeDispatchCount++] = CD3DX12_RESOURCE_BARRIER::Transition(motionVectors, D3D12_RESOURCE_STATE_COMMON, shaderReadState);
	beforeDispatch[beforeDispatchCount++] = CD3DX12_RESOURCE_BARRIER::Transition(depth, D3D12_RESOURCE_STATE_COMMON, shaderReadState);
	beforeDispatch[beforeDispatchCount++] = CD3DX12_RESOURCE_BARRIER::Transition(output, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	if (opaqueOnly && reactiveMask) {
		beforeDispatch[beforeDispatchCount++] = CD3DX12_RESOURCE_BARRIER::Transition(opaqueOnly, D3D12_RESOURCE_STATE_COMMON, shaderReadState);
	}
	if (reactiveMask && (opaqueOnly || pipboyMask)) {
		// FSR's reactive generation and the optional Pipboy merge both write
		// this resource before the SDK consumes it as a read-only input.
		beforeDispatch[beforeDispatchCount++] = CD3DX12_RESOURCE_BARRIER::Transition(reactiveMask, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	}
	a_commandList->ResourceBarrier(beforeDispatchCount, beforeDispatch);

	const auto succeeded = FidelityFX::GetSingleton()->UpscaleD3D12(
		DX12SwapChain::GetSingleton()->GetD3D12Device(),
		a_commandList,
		color,
		output,
		motionVectors,
		depth,
		reactiveMask,
		opaqueOnly,
		pipboyMask,
		a_frameIndex,
		fsrInputJitters[a_frameIndex],
		fsrInputRenderSizes[a_frameIndex],
		fsrInputDisplaySizes[a_frameIndex],
		settings.sharpness);

	D3D12_RESOURCE_BARRIER afterDispatch[6]{};
	UINT afterDispatchCount = 0;
	afterDispatch[afterDispatchCount++] = CD3DX12_RESOURCE_BARRIER::Transition(color, shaderReadState, D3D12_RESOURCE_STATE_COMMON);
	afterDispatch[afterDispatchCount++] = CD3DX12_RESOURCE_BARRIER::Transition(motionVectors, shaderReadState, D3D12_RESOURCE_STATE_COMMON);
	afterDispatch[afterDispatchCount++] = CD3DX12_RESOURCE_BARRIER::Transition(depth, shaderReadState, D3D12_RESOURCE_STATE_COMMON);
	afterDispatch[afterDispatchCount++] = CD3DX12_RESOURCE_BARRIER::Transition(output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
	if (opaqueOnly && reactiveMask) {
		afterDispatch[afterDispatchCount++] = CD3DX12_RESOURCE_BARRIER::Transition(opaqueOnly, shaderReadState, D3D12_RESOURCE_STATE_COMMON);
	}
	if (reactiveMask && (opaqueOnly || pipboyMask)) {
		afterDispatch[afterDispatchCount++] = CD3DX12_RESOURCE_BARRIER::Transition(reactiveMask, shaderReadState, D3D12_RESOURCE_STATE_COMMON);
	}
	a_commandList->ResourceBarrier(afterDispatchCount, afterDispatch);

	return succeeded;
}

bool Upscaling::EvaluateExternalFrameGeneration(ID3D12GraphicsCommandList* a_commandList, uint32_t a_frameIndex)
{
	if (DX12SwapChain::GetSingleton()->IsLoadingRecoveryPending()) {
		if (a_frameIndex < externalFrameGenerationInputsReady.size()) externalFrameGenerationInputsReady[a_frameIndex] = false;
		return false;
	}
	if (a_frameIndex >= externalFrameGenerationInputsReady.size() || !externalFrameGenerationInputsReady[a_frameIndex]) {
		return false;
	}

	auto* color = dlssgHUDLessD3D12[a_frameIndex].get();
	// Match the scene that Present will compose with UI. Comparing the raw SR
	// output against the sharpened/NR result makes FSR classify scene changes
	// as UI and copy the real frame over its interpolated pixels.
	if (dlssD3D12Sharpened[a_frameIndex] && dlssSharpenedD3D12[a_frameIndex]) {
		color = dlssSharpenedD3D12[a_frameIndex].get();
	}
	auto* motionVectors = dlssgMotionVectorD3D12[a_frameIndex].get();
	auto* depth = dlssgDepthD3D12[a_frameIndex].get();
	if (!color || !motionVectors || !depth || !a_commandList) {
		externalFrameGenerationInputsReady[a_frameIndex] = false;
		ReportFeatureRequestFailure(FeatureRequest::kFSRFrameGeneration, "FSR frame generation inputs");
		return false;
	}

	FrameTiming::Gpu12Scope gpu(a_commandList, "FG.ExternalPrepare");
	const auto shaderReadState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
	D3D12_RESOURCE_BARRIER beforeDispatch[3]{};
	UINT beforeDispatchCount = 0;
	beforeDispatch[beforeDispatchCount++] = CD3DX12_RESOURCE_BARRIER::Transition(color, D3D12_RESOURCE_STATE_COMMON, shaderReadState);
	beforeDispatch[beforeDispatchCount++] = CD3DX12_RESOURCE_BARRIER::Transition(motionVectors, D3D12_RESOURCE_STATE_COMMON, shaderReadState);
	beforeDispatch[beforeDispatchCount++] = CD3DX12_RESOURCE_BARRIER::Transition(depth, D3D12_RESOURCE_STATE_COMMON, shaderReadState);
	a_commandList->ResourceBarrier(beforeDispatchCount, beforeDispatch);

	auto dx12SwapChain = DX12SwapChain::GetSingleton();
	const auto succeeded = activeFGProvider == FGProvider::XeSS ?
		XeSS::GetSingleton()->TagFrame(a_commandList, color, motionVectors, depth, jitter,
			dlssgInputRenderSizes[a_frameIndex], dlssgInputDisplaySizes[a_frameIndex]) :
		FidelityFX::GetSingleton()->ConfigureFrameGeneration(
		dx12SwapChain->GetD3D12Device(),
		a_commandList,
		dx12SwapChain->swapChain.get(),
		color,
		motionVectors,
		depth,
		color,
		nullptr,
		jitter,
		dlssgInputRenderSizes[a_frameIndex],
		dlssgInputDisplaySizes[a_frameIndex],
		externalFrameGenerationColorFormats[a_frameIndex],
		externalFrameGenerationFrameIDs[a_frameIndex],
		true);

	D3D12_RESOURCE_BARRIER afterDispatch[3]{};
	UINT afterDispatchCount = 0;
	afterDispatch[afterDispatchCount++] = CD3DX12_RESOURCE_BARRIER::Transition(color, shaderReadState, D3D12_RESOURCE_STATE_COMMON);
	afterDispatch[afterDispatchCount++] = CD3DX12_RESOURCE_BARRIER::Transition(motionVectors, shaderReadState, D3D12_RESOURCE_STATE_COMMON);
	afterDispatch[afterDispatchCount++] = CD3DX12_RESOURCE_BARRIER::Transition(depth, shaderReadState, D3D12_RESOURCE_STATE_COMMON);
	a_commandList->ResourceBarrier(afterDispatchCount, afterDispatch);

	externalFrameGenerationInputsReady[a_frameIndex] = false;
	if (succeeded) {
		ClearFeatureRequestFailure(FeatureRequest::kFSRFrameGeneration);
	} else {
		ReportFeatureRequestFailure(FeatureRequest::kFSRFrameGeneration, "FSR frame generation evaluate");
	}
	return succeeded;
}

void Upscaling::TagDLSSGInputs(ID3D12GraphicsCommandList* a_commandList, uint32_t a_frameIndex)
{
	if (DX12SwapChain::GetSingleton()->IsLoadingRecoveryPending()) {
		if (a_frameIndex < dlssgInputsReady.size()) dlssgInputsReady[a_frameIndex] = false;
		Streamline::GetSingleton()->ClearDLSSGResourceTags(a_commandList);
		return;
	}
	if (a_frameIndex >= dlssgInputsReady.size() || !dlssgInputsReady[a_frameIndex]) {
		auto streamline = Streamline::GetSingleton();
		if (streamline->NeedsDLSSGPresentSafety()) {
			if (!frameGenerationActive && streamline->dlssgActive) {
				streamline->RequestDLSSGDisable();
			}
			streamline->ClearDLSSGResourceTags(a_commandList);
		}
		return;
	}

	const auto frameTokenIndex = dlssgInputFrameTokenIndices[a_frameIndex];
	auto streamline = Streamline::GetSingleton();
	auto* hudlessColor = dlssD3D12PresentFinal[a_frameIndex].get();
	if (!hudlessColor) {
		hudlessColor = dlssgHUDLessD3D12[a_frameIndex].get();
	}
	streamline->TagDLSSGResources(
		hudlessColor,
		dlssgMotionVectorD3D12[a_frameIndex].get(),
		dlssgDepthD3D12[a_frameIndex].get(),
		nullptr,
		a_commandList,
		frameTokenIndex,
		dlssgInputRenderSizes[a_frameIndex],
		dlssgInputDisplaySizes[a_frameIndex]);
	streamline->SetPresentFrameIndex(frameTokenIndex);

	dlssgInputsReady[a_frameIndex] = false;
}

void Upscaling::EnsureDilatedMotionVectorResource()
{
	D3D11_TEXTURE2D_DESC texDesc{};
	auto foundTextureDesc = false;

	if (upscalingTexture && upscalingTexture->resource) {
		texDesc = upscalingTexture->desc;
		foundTextureDesc = true;
	}
	else {
		auto renderer = RE::BSGraphics::GetRendererData();
		auto& main = renderer->renderTargets[Util::ResolveRenderTarget(Util::RenderTarget::kMain)];
		if (main.texture) {
			reinterpret_cast<ID3D11Texture2D*>(main.texture)->GetDesc(&texDesc);
			foundTextureDesc = true;
		}
	}

	if (!foundTextureDesc) {
		logger::warn("[Upscaling] Could not create FG dilation texture: no valid source texture");
		return;
	}

	// Retain the existing allocation across frames; only a descriptor change recreates it.
	texDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
	texDesc.Format = DXGI_FORMAT_R16G16_FLOAT;
	EnsureTexture2D(texDesc, dilatedMotionVectorTexture, false, true);
}

void Upscaling::DeferNRUntilPresent(bool a_settingsChanged)
{
	nrAwaitingPresent = true;
	if (a_settingsChanged) { ++nrSettingsGeneration; }
}

void Upscaling::OnNRPresentComplete(uint32_t a_slot)
{
	if (a_slot >= nrEvaluatedGeneration.size()) { return; }
	const auto generation = nrEvaluatedGeneration[a_slot];
	nrEvaluatedGeneration[a_slot] = 0;
	if (!nrAwaitingPresent || generation != nrSettingsGeneration) {
		return;
	}
	nrAwaitingPresent = false;
	// The first SR-only frame may already have consumed the common reset.
	// Reset again for the first NR evaluation with the new settings/guides.
	Streamline::GetSingleton()->RequestTemporalReset();
	logger::info("[DLSS-NR] SR-only Present completed for generation {}; NR permitted from next frame", generation);
}

void Upscaling::DestroyUpscalingResources(bool a_preserveNativeNR, bool a_interopIdle)
{
	// A settings change can be presented before a queued resize is processed.
	// Require a fresh Present after resource teardown as well.
	DeferNRUntilPresent();
	if (!a_preserveNativeNR) {
		bool haveNRGuides = false;
		for (size_t i = 0; i < kDX12FrameCount; ++i) {
			haveNRGuides |= nrMotionSharedTextures[i] || nrMotionD3D12[i] || nrDepthSharedTextures[i] || nrDepthD3D12[i];
		}
		if (haveNRGuides && !a_interopIdle && !DX12SwapChain::GetSingleton()->WaitForInteropIdle()) {
			logger::error("[DLSS-NR] Guide release deferred by failed GPU drain; retaining resources");
			return;
		}
		for (size_t i = 0; i < kDX12FrameCount; ++i) {
			nrMotionD3D12[i] = nullptr;
			nrMotionSharedTextures[i].reset();
			nrDepthD3D12[i] = nullptr;
			nrDepthSharedTextures[i].reset();
		}
	}
	dlssDepthCaptureFrames.fill(0);
	nrMotionReady.fill(false);
	nrMotionHistoryValid = false;
	fsrDepthCaptureFrames.fill(0);
	PipboyTemporalMask::Release();
	pipboyMaskReady.fill(false);
	RetireD3D11Texture(upscalingTexture);
	RetireD3D11Texture(spatialFallbackTexture);
	RetireD3D11Texture(dilatedMotionVectorTexture);
	RetireD3D11Texture(dlssgHUDLessTexture);
	RetireD3D11Texture(frameGenerationPreAlphaTexture);
	RetireD3D11Texture(frameGenerationMotionVectorTexture);
	RetireD3D11Texture(frameGenerationDepthTexture);
	for (auto& alpha : frameWarpAlpha) {
		RetireSharedD3D12Texture(alpha.texture, alpha.shared);
		alpha.stamp = 0;
	}
	frameWarpAlphaUnavailable = false;
	dlssAlpha = {};
	preAlphaWarpSlot = kDX12FrameCount;
	frameGenerationPreAlphaReady = false;
	frameGenerationPreAlphaFrame = 0;
	frameGenerationBuffersReady = false;
	for (std::size_t i = 0; i < dlssgInputsReady.size(); ++i) {
		RetireSharedD3D12Texture(pipboyMaskSharedTextures[i], pipboyMaskD3D12[i]);
		RetireSharedD3D12Texture(dlssInputSharedTextures[i], dlssInputD3D12[i]);
		if (!a_preserveNativeNR) {
			RetireSharedD3D12Texture(dlssSharpenedSharedTextures[i], dlssSharpenedD3D12[i]);
			RetireSharedD3D12Texture(dlssgHUDLessSharedTextures[i], dlssgHUDLessD3D12[i]);
		}
		RetireSharedD3D12Texture(dlssgMotionVectorSharedTextures[i], dlssgMotionVectorD3D12[i]);
		RetireSharedD3D12Texture(dlssgDepthSharedTextures[i], dlssgDepthD3D12[i]);
		RetireSharedD3D12Texture(dlssMotionVectorSharedTextures[i], dlssMotionVectorD3D12[i]);
		RetireSharedD3D12Texture(dlssDepthSharedTextures[i], dlssDepthD3D12[i]);
		RetireSharedD3D12Texture(dlssTransparencyMaskSharedTextures[i], dlssTransparencyMaskD3D12[i]);
		RetireSharedD3D12Texture(enbFallbackSharedTextures[i], enbFallbackD3D12[i]);
		RetireSharedD3D12Texture(fsrInputSharedTextures[i], fsrInputD3D12[i]);
		RetireSharedD3D12Texture(fsrOutputSharedTextures[i], fsrOutputD3D12[i]);
		RetireSharedD3D12Texture(fsrOpaqueOnlySharedTextures[i], fsrOpaqueOnlyD3D12[i]);
		RetireSharedD3D12Texture(fsrReactiveMaskSharedTextures[i], fsrReactiveMaskD3D12[i]);
		RetireSharedD3D12Texture(fsrMotionVectorSharedTextures[i], fsrMotionVectorD3D12[i]);
		RetireSharedD3D12Texture(fsrDepthSharedTextures[i], fsrDepthD3D12[i]);
		RetireD3D12Resource(dlssD3D12PresentFinal[i]);
		dlssgInputsReady[i] = false;
		externalFrameGenerationInputsReady[i] = false;
		fsrD3D12InputsReady[i] = false;
		dlssD3D12InputsReady[i] = false;
		dlssD3D12Sharpened[i] = false;
		dlssD3D12TransparencyMaskReady[i] = false;
		dlssgInputFrameTokenIndices[i] = std::numeric_limits<uint32_t>::max();
		dlssgInputRenderSizes[i] = { 0.0f, 0.0f };
		dlssgInputDisplaySizes[i] = { 0.0f, 0.0f };
		fsrInputJitters[i] = { 0.0f, 0.0f };
		fsrInputRenderSizes[i] = { 0.0f, 0.0f };
		fsrInputDisplaySizes[i] = { 0.0f, 0.0f };
		dlssD3D12ColorFormats[i] = DXGI_FORMAT_UNKNOWN;
		dlssD3D12MotionVectorFormats[i] = DXGI_FORMAT_UNKNOWN;
		dlssD3D12DepthFormats[i] = DXGI_FORMAT_UNKNOWN;
	}
}

namespace
{
	struct alignas(16) SSLRCoordinateCB
	{
		float2 allocationUVScale;
		float2 inverseAllocationUVScale;
	};
	static_assert(sizeof(SSLRCoordinateCB) == 16);

	ID3D11Buffer* GetSSLRCoordinateBuffer(float a_widthScale, float a_heightScale)
	{
		static std::unique_ptr<ConstantBuffer> coordinateBuffer;
		static SSLRCoordinateCB currentData{};
		static bool initialized = false;

		if (!coordinateBuffer) {
			coordinateBuffer = std::make_unique<ConstantBuffer>(ConstantBufferDesc<SSLRCoordinateCB>(true));
		}

		const SSLRCoordinateCB data{
			{ a_widthScale, a_heightScale },
			{ 1.0f / std::max(a_widthScale, std::numeric_limits<float>::epsilon()),
				1.0f / std::max(a_heightScale, std::numeric_limits<float>::epsilon()) }
		};
		if (!initialized || std::memcmp(&currentData, &data, sizeof(data)) != 0) {
			coordinateBuffer->Update(data);
			currentData = data;
			initialized = true;
		}

		return coordinateBuffer->CB();
	}

}

void Upscaling::PatchSSRShader()
{
	static auto rendererData = RE::BSGraphics::GetRendererData();
	auto context = reinterpret_cast<ID3D11DeviceContext*>(rendererData->context);
	const auto ratios = GetDynamicResolutionRatios();

	// The ray equation and depth-mip DDA stay in allocation UV. The scale
	// supplies the active allocation bounds and converts confidence distances
	// back to logical UV without perturbing integer mip-cell traversal.
	auto buffer = GetSSLRCoordinateBuffer(
		ratios.width,
		ratios.height);
	context->PSSetConstantBuffers(13, 1, &buffer);

	// Replace the game's SSR pixel shader with our custom one that fixes scaled render targets
	context->PSSetShader(GetBSImagespaceShaderSSLRRaytracing(), nullptr, 0);
}
