#include "XeSS.h"
#include "DX12SwapChain.h"
#ifdef UPSCALING_NR_CAPTURE
#include "NRDiagnosticCapture.h"
#endif
#include "SwapChainCreationObserver.h"
#include "ENBRenderDomain.h"
#include "ENBTiledLighting.h"
#include "NativeInterfaceUI.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <d3dcompiler.h>
#include <limits>
#include <string_view>

#include "D3D12UIComposite.h"
#include "FidelityFX.h"
#include "OSD.h"
#include "Streamline.h"
#include "Upscaling.h"
#include "UpscalingMenu.h"
#include "ReShadeDepth.h"
#include "third_party/RTX40MFGUnlock/integration.h"

extern bool enbLoaded;

namespace
{
	bool IsAppGPULatencySampleFrame(uint32_t frame)
	{
		return frame % 16 == 0 && Upscaling::GetSingleton()->settings.osdMode != 0 &&
			!DX12SwapChain::GetSingleton()->UsesNativePresentation() &&
			!Streamline::GetSingleton()->UsesReflexLatencyReport();
	}

	UINT GetPresentFlags(IDXGISwapChain* chain, UINT flags, UINT chainFlags, UINT syncInterval, bool forceTearing, bool dlssgPresentSafety)
	{
		const UINT withoutTearing = flags & ~DXGI_PRESENT_ALLOW_TEARING;
		if (syncInterval || dlssgPresentSafety || !(chainFlags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) ||
			(!forceTearing && !(flags & DXGI_PRESENT_ALLOW_TEARING))) {
			return withoutTearing;
		}
		FrameTiming::CpuScope timing("Present.GetFullscreenState");
		BOOL fullscreen = TRUE;
		return SUCCEEDED(chain->GetFullscreenState(&fullscreen, nullptr)) && !fullscreen ?
			withoutTearing | DXGI_PRESENT_ALLOW_TEARING : withoutTearing;
	}

	struct LoadedImage
	{
		std::uintptr_t base = 0;
		std::size_t size = 0;
		const IMAGE_NT_HEADERS64* ntHeaders = nullptr;
	};

	bool GetLoadedImage(HMODULE a_module, LoadedImage& a_image)
	{
		if (!a_module) {
			return false;
		}

		const auto base = reinterpret_cast<std::uintptr_t>(a_module);
		const auto* dosHeader = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
		if (dosHeader->e_magic != IMAGE_DOS_SIGNATURE || dosHeader->e_lfanew <= 0) {
			return false;
		}

		const auto* ntHeaders = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dosHeader->e_lfanew);
		if (ntHeaders->Signature != IMAGE_NT_SIGNATURE ||
			ntHeaders->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC ||
			ntHeaders->OptionalHeader.SizeOfImage == 0) {
			return false;
		}

		a_image.base = base;
		a_image.size = ntHeaders->OptionalHeader.SizeOfImage;
		a_image.ntHeaders = ntHeaders;
		return true;
	}

	/**
	 * @brief Keep every fence that sl.common makes a queue wait on alive.
	 *
	 * sl.common remembers those fences per queue as raw pointers. DLSS-G leaves one
	 * behind each time it is unloaded, and the first GPU stall over 500 ms makes
	 * sl.common walk the list and call the freed fence. Every later Present then
	 * fails the same way. One small fence per DLSS-G activation is never released.
	 */
	struct ID3D12CommandQueue_Wait_KeepStreamlineFences
	{
		static HRESULT STDMETHODCALLTYPE thunk(ID3D12CommandQueue* This, ID3D12Fence* a_fence, UINT64 a_value)
		{
			const auto caller = reinterpret_cast<std::uintptr_t>(_ReturnAddress());
			if (a_fence && caller - image.base < image.size) {
				const std::scoped_lock lock(mutex);
				if (std::ranges::find(fences, a_fence) == fences.end()) {
					a_fence->AddRef();
					fences.push_back(a_fence);
				}
			}
			return func(This, a_fence, a_value);
		}

		static void Install(ID3D12CommandQueue* a_queue)
		{
			if (image.base || !GetLoadedImage(GetModuleHandleW(L"sl.common.dll"), image)) {
				return;
			}
			// Another thread may call Wait between the vtable write and the assignment of func.
			*(std::uintptr_t*)&func = (*reinterpret_cast<std::uintptr_t**>(a_queue))[15];
			stl::detour_vfunc<15, ID3D12CommandQueue_Wait_KeepStreamlineFences>(a_queue);
		}

		static inline REL::Relocation<decltype(thunk)> func;
		static inline LoadedImage image;
		static inline std::mutex mutex;
		static inline std::vector<ID3D12Fence*> fences;
	};

	template <std::size_t N, std::size_t M>
	std::uintptr_t FindUniqueExecutablePattern(
		const LoadedImage& a_image,
		const std::array<std::uint8_t, N>& a_pattern,
		const char (&a_mask)[M])
	{
		static_assert(N + 1 == M);
		std::uintptr_t match = 0;
		const auto* section = IMAGE_FIRST_SECTION(a_image.ntHeaders);
		for (WORD sectionIndex = 0; sectionIndex < a_image.ntHeaders->FileHeader.NumberOfSections; ++sectionIndex, ++section) {
			if ((section->Characteristics & IMAGE_SCN_MEM_EXECUTE) == 0 || section->VirtualAddress >= a_image.size) {
				continue;
			}

			const auto sectionSize = std::min<std::size_t>(
				section->Misc.VirtualSize ? section->Misc.VirtualSize : section->SizeOfRawData,
				a_image.size - section->VirtualAddress);
			if (sectionSize < N) {
				continue;
			}

			const auto* begin = reinterpret_cast<const std::uint8_t*>(a_image.base + section->VirtualAddress);
			for (std::size_t offset = 0; offset <= sectionSize - N; ++offset) {
				bool matches = true;
				for (std::size_t byteIndex = 0; byteIndex < N; ++byteIndex) {
					if (a_mask[byteIndex] != '?' && begin[offset + byteIndex] != a_pattern[byteIndex]) {
						matches = false;
						break;
					}
				}
				if (!matches) {
					continue;
				}

				const auto candidate = reinterpret_cast<std::uintptr_t>(begin + offset);
				if (match != 0) {
					return 0;
				}
				match = candidate;
			}
		}
		return match;
	}

	std::uintptr_t ResolveRipRelativeAddress(
		std::uintptr_t a_instruction,
		std::size_t a_displacementOffset,
		std::size_t a_instructionLength)
	{
		std::int32_t displacement = 0;
		std::memcpy(
			&displacement,
			reinterpret_cast<const void*>(a_instruction + a_displacementOffset),
			sizeof(displacement));
		return a_instruction + a_instructionLength + displacement;
	}

	std::uintptr_t* FindImportSlot(const LoadedImage& a_image, std::string_view a_dllName, std::string_view a_functionName)
	{
		const auto& importDirectory =
			a_image.ntHeaders->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
		if (!importDirectory.VirtualAddress || !importDirectory.Size || importDirectory.VirtualAddress >= a_image.size) {
			return nullptr;
		}

		const auto isRvaInImage = [&a_image](std::uintptr_t a_rva, std::size_t a_size = 1) {
			return a_rva < a_image.size && a_size <= a_image.size - a_rva;
		};
		const auto importEnd = std::min<std::uintptr_t>(
			a_image.size,
			static_cast<std::uintptr_t>(importDirectory.VirtualAddress) + importDirectory.Size);
		std::uintptr_t* match = nullptr;
		for (auto descriptorRva = static_cast<std::uintptr_t>(importDirectory.VirtualAddress);
			descriptorRva < importEnd && isRvaInImage(descriptorRva, sizeof(IMAGE_IMPORT_DESCRIPTOR));
			descriptorRva += sizeof(IMAGE_IMPORT_DESCRIPTOR)) {
			const auto* descriptor = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(a_image.base + descriptorRva);
			if (!descriptor->Name) {
				break;
			}
			if (!descriptor->OriginalFirstThunk ||
				!isRvaInImage(descriptor->Name) ||
				!isRvaInImage(descriptor->OriginalFirstThunk, sizeof(IMAGE_THUNK_DATA64)) ||
				!isRvaInImage(descriptor->FirstThunk, sizeof(IMAGE_THUNK_DATA64))) {
				continue;
			}

			const auto* importedDll = reinterpret_cast<const char*>(a_image.base + descriptor->Name);
			if (_stricmp(importedDll, a_dllName.data()) != 0) {
				continue;
			}

			const auto* nameThunk = reinterpret_cast<const IMAGE_THUNK_DATA64*>(a_image.base + descriptor->OriginalFirstThunk);
			auto* addressThunk = reinterpret_cast<IMAGE_THUNK_DATA64*>(a_image.base + descriptor->FirstThunk);
			for (std::size_t index = 0;; ++index) {
				const auto nameThunkRva = static_cast<std::uintptr_t>(descriptor->OriginalFirstThunk) + index * sizeof(IMAGE_THUNK_DATA64);
				const auto addressThunkRva = static_cast<std::uintptr_t>(descriptor->FirstThunk) + index * sizeof(IMAGE_THUNK_DATA64);
				if (!isRvaInImage(nameThunkRva, sizeof(IMAGE_THUNK_DATA64)) ||
					!isRvaInImage(addressThunkRva, sizeof(IMAGE_THUNK_DATA64)) ||
					!nameThunk[index].u1.AddressOfData) {
					break;
				}
				if (IMAGE_SNAP_BY_ORDINAL64(nameThunk[index].u1.Ordinal) ||
					!isRvaInImage(nameThunk[index].u1.AddressOfData, sizeof(IMAGE_IMPORT_BY_NAME))) {
					continue;
				}

				const auto* importByName = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(
					a_image.base + nameThunk[index].u1.AddressOfData);
				if (std::string_view(reinterpret_cast<const char*>(importByName->Name)) != a_functionName) {
					continue;
				}

				auto* candidate = reinterpret_cast<std::uintptr_t*>(&addressThunk[index].u1.Function);
				if (match) {
					return nullptr;
				}
				match = candidate;
			}
		}
		return match;
	}

	bool PatchImportPair(
		std::uintptr_t* a_firstSlot,
		std::uintptr_t a_firstValue,
		std::uintptr_t* a_secondSlot,
		std::uintptr_t a_secondValue)
	{
		DWORD firstProtection = 0;
		if (!VirtualProtect(a_firstSlot, sizeof(*a_firstSlot), PAGE_READWRITE, &firstProtection)) {
			return false;
		}

		DWORD secondProtection = 0;
		if (!VirtualProtect(a_secondSlot, sizeof(*a_secondSlot), PAGE_READWRITE, &secondProtection)) {
			DWORD ignoredProtection = 0;
			VirtualProtect(a_firstSlot, sizeof(*a_firstSlot), firstProtection, &ignoredProtection);
			return false;
		}

		InterlockedExchangePointer(
			reinterpret_cast<void* volatile*>(a_firstSlot),
			reinterpret_cast<void*>(a_firstValue));
		InterlockedExchangePointer(
			reinterpret_cast<void* volatile*>(a_secondSlot),
			reinterpret_cast<void*>(a_secondValue));

		DWORD ignoredProtection = 0;
		const auto secondRestored = VirtualProtect(
			a_secondSlot, sizeof(*a_secondSlot), secondProtection, &ignoredProtection);
		const auto firstRestored = VirtualProtect(
			a_firstSlot, sizeof(*a_firstSlot), firstProtection, &ignoredProtection);
		FlushInstructionCache(GetCurrentProcess(), a_firstSlot, sizeof(*a_firstSlot));
		FlushInstructionCache(GetCurrentProcess(), a_secondSlot, sizeof(*a_secondSlot));
		return firstRestored && secondRestored;
	}

	void InstallSideAimUnicodeWndProcCompatibility()
	{
		static bool attempted = false;
		if (attempted) {
			return;
		}
		attempted = true;

		const auto sideAim = GetModuleHandleW(L"SideAimAni.dll");
		if (!sideAim) {
			return;
		}

		LoadedImage image{};
		if (!GetLoadedImage(sideAim, image)) {
			logger::warn("[DX12SwapChain] SideAimAni.dll has invalid PE headers; Unicode WndProc compatibility was not installed");
			return;
		}

		constexpr std::array<std::uint8_t, 20> directWndProcCallPattern{
			0x48, 0x8B, 0x05, 0, 0, 0, 0,
			0x4C, 0x8B, 0xCF,
			0x4C, 0x8B, 0xC6,
			0x8B, 0xD5,
			0x49, 0x8B, 0xCE,
			0xFF, 0xD0
		};
		const auto directWndProcCall = FindUniqueExecutablePattern(
			image,
			directWndProcCallPattern,
			"xxx????xxxxxxxxxxxxx");

		constexpr std::array<std::uint8_t, 45> wndProcInstallPattern{
			0x48, 0x8B, 0xF0,
			0xBA, 0xFC, 0xFF, 0xFF, 0xFF,
			0x48, 0x8B, 0xC8,
			0xFF, 0x15, 0, 0, 0, 0,
			0x48, 0x89, 0x05, 0, 0, 0, 0,
			0x4C, 0x8D, 0x05, 0, 0, 0, 0,
			0xBA, 0xFC, 0xFF, 0xFF, 0xFF,
			0x48, 0x8B, 0xCE,
			0xFF, 0x15, 0, 0, 0, 0
		};
		const auto wndProcInstall = FindUniqueExecutablePattern(
			image,
			wndProcInstallPattern,
			"xxxxxxxxxxxxx????xxx????xxx????xxxxxxxxxx????");
		if (!directWndProcCall || !wndProcInstall) {
			logger::warn("[DX12SwapChain] SideAimAni.dll WndProc signature is unsupported; Unicode WndProc compatibility was not installed");
			return;
		}

		auto* getWindowLongPtrSlot = FindImportSlot(image, "user32.dll", "GetWindowLongPtrA");
		auto* setWindowLongPtrSlot = FindImportSlot(image, "user32.dll", "SetWindowLongPtrA");
		if (!getWindowLongPtrSlot || !setWindowLongPtrSlot) {
			logger::warn("[DX12SwapChain] SideAimAni.dll ANSI WndProc imports could not be resolved");
			return;
		}

		const auto savedWndProcFromCall = ResolveRipRelativeAddress(directWndProcCall, 3, 7);
		const auto getImportFromInstall = ResolveRipRelativeAddress(wndProcInstall + 11, 2, 6);
		const auto savedWndProcFromInstall = ResolveRipRelativeAddress(wndProcInstall + 17, 3, 7);
		const auto setImportFromInstall = ResolveRipRelativeAddress(wndProcInstall + 39, 2, 6);
		if (savedWndProcFromCall != savedWndProcFromInstall ||
			getImportFromInstall != reinterpret_cast<std::uintptr_t>(getWindowLongPtrSlot) ||
			setImportFromInstall != reinterpret_cast<std::uintptr_t>(setWindowLongPtrSlot)) {
			logger::warn("[DX12SwapChain] SideAimAni.dll WndProc signature references do not match its imports");
			return;
		}

		const auto user32 = GetModuleHandleW(L"user32.dll");
		const auto getWindowLongPtrA = reinterpret_cast<std::uintptr_t>(GetProcAddress(user32, "GetWindowLongPtrA"));
		const auto setWindowLongPtrA = reinterpret_cast<std::uintptr_t>(GetProcAddress(user32, "SetWindowLongPtrA"));
		const auto getWindowLongPtrW = reinterpret_cast<std::uintptr_t>(GetProcAddress(user32, "GetWindowLongPtrW"));
		const auto setWindowLongPtrW = reinterpret_cast<std::uintptr_t>(GetProcAddress(user32, "SetWindowLongPtrW"));
		if (!getWindowLongPtrA || !setWindowLongPtrA || !getWindowLongPtrW || !setWindowLongPtrW ||
			*getWindowLongPtrSlot != getWindowLongPtrA || *setWindowLongPtrSlot != setWindowLongPtrA) {
			logger::warn("[DX12SwapChain] SideAimAni.dll WndProc imports were already modified; Unicode compatibility was not installed");
			return;
		}

		if (!PatchImportPair(
				getWindowLongPtrSlot,
				getWindowLongPtrW,
				setWindowLongPtrSlot,
				setWindowLongPtrW)) {
			logger::warn("[DX12SwapChain] Could not patch SideAimAni.dll WndProc imports");
			return;
		}

		logger::info("[DX12SwapChain] Installed SideAimAni.dll Unicode WndProc compatibility");
	}

	LRESULT CALLBACK DX12SwapChainWndProc(HWND a_hwnd, UINT a_msg, WPARAM a_wParam, LPARAM a_lParam)
	{
		auto* streamline = Streamline::GetSingleton();
		if (streamline->GetPCLStatsWindowMessage() != 0 && a_msg == streamline->GetPCLStatsWindowMessage()) {
			streamline->OnPCLStatsPing();
		}

		auto* swapChain = DX12SwapChain::GetSingleton();
		swapChain->OnWindowMessage(a_msg, a_wParam, a_lParam);
		return swapChain->CallOriginalWndProc(a_hwnd, a_msg, a_wParam, a_lParam);
	}

	double QueryDesktopRefreshHz(IDXGISwapChain* a_swapChain)
	{
		if (!a_swapChain) {
			return 0.0;
		}

		winrt::com_ptr<IDXGIOutput> output;
		if (FAILED(a_swapChain->GetContainingOutput(output.put())) || !output) {
			return 0.0;
		}

		DXGI_OUTPUT_DESC outputDesc{};
		if (FAILED(output->GetDesc(&outputDesc))) {
			return 0.0;
		}

		DEVMODEW displayMode{};
		displayMode.dmSize = sizeof(displayMode);
		if (!EnumDisplaySettingsW(outputDesc.DeviceName, ENUM_CURRENT_SETTINGS, &displayMode) || displayMode.dmDisplayFrequency == 0) {
			return 0.0;
		}

		return static_cast<double>(displayMode.dmDisplayFrequency);
	}

	const char* HResultName(HRESULT a_result)
	{
		switch (a_result) {
		case S_OK:
			return "S_OK";
		case DXGI_ERROR_DEVICE_HUNG:
			return "DXGI_ERROR_DEVICE_HUNG";
		case DXGI_ERROR_DEVICE_REMOVED:
			return "DXGI_ERROR_DEVICE_REMOVED";
		case DXGI_ERROR_DEVICE_RESET:
			return "DXGI_ERROR_DEVICE_RESET";
		case DXGI_ERROR_DRIVER_INTERNAL_ERROR:
			return "DXGI_ERROR_DRIVER_INTERNAL_ERROR";
		case DXGI_ERROR_INVALID_CALL:
			return "DXGI_ERROR_INVALID_CALL";
		case DXGI_ERROR_ACCESS_DENIED:
			return "DXGI_ERROR_ACCESS_DENIED";
		case DXGI_ERROR_WAS_STILL_DRAWING:
			return "DXGI_ERROR_WAS_STILL_DRAWING";
		default:
			return "UNKNOWN";
		}
	}

	bool LogStreamlineProxy(Streamline* a_streamline, const char* a_name, IUnknown* a_interface)
	{
		if (!a_streamline || !a_streamline->slGetNativeInterface || !a_interface) {
			return false;
		}

		void* nativeInterface = nullptr;
		if (SL_FAILED(result, a_streamline->slGetNativeInterface(a_interface, &nativeInterface))) {
			logger::warn("[DX12SwapChain] slGetNativeInterface({}) failed: {}", a_name, magic_enum::enum_name(result));
			return false;
		}

		const auto isProxy = nativeInterface && nativeInterface != a_interface;
		logger::info(
			"[DX12SwapChain] Streamline proxy check {} proxy={} interface={} native={}",
			a_name,
			isProxy,
			static_cast<void*>(a_interface),
			nativeInterface);

		if (nativeInterface) {
			static_cast<IUnknown*>(nativeInterface)->Release();
		}

		return isProxy;
	}

	bool UpgradeSwapChainForStreamline(Streamline* a_streamline, winrt::com_ptr<IDXGISwapChain4>& a_chain)
	{
		if (!a_streamline || !a_streamline->slUpgradeInterface || !a_chain) return false;

		IDXGISwapChain* upgraded = a_chain.get();
		if (SL_FAILED(result, a_streamline->slUpgradeInterface(reinterpret_cast<void**>(&upgraded)))) {
			logger::warn("[DX12SwapChain] Could not upgrade swapchain for Streamline: {}", magic_enum::enum_name(result));
			return false;
		}
		if (upgraded && upgraded != a_chain.get()) {
			winrt::com_ptr<IDXGISwapChain> owner;
			owner.attach(upgraded);
			auto upgraded4 = owner.try_as<IDXGISwapChain4>();
			if (!upgraded4) {
				logger::warn("[DX12SwapChain] Streamline wrapper does not expose IDXGISwapChain4");
				return false;
			}
			a_chain = std::move(upgraded4);
		}
		return LogStreamlineProxy(a_streamline, "swapChain.afterUpgrade", a_chain.get());
	}

	// Streamline wraps only the DLSS-G presenter unless [Settings]
	// bStreamlineWrapAllFG restores 1.8.0's wrapping of every presenter.
	// Unwrapped XeSS/FSR presenters match 1.7.2: no SL Present hooks and so no
	// SL VRAM budget tracking; Reflex/PCL use explicit SL calls, not hooks.
	bool StreamlineWrapsNonDLSSGPresenters()
	{
		return Upscaling::GetSingleton()->settings.streamlineWrapAllFG != 0;
	}

	void EnableStreamlinePresentForExternalFG(winrt::com_ptr<IDXGISwapChain4>& a_chain)
	{
		auto* streamline = Streamline::GetSingleton();
		if (!streamline->UsesD3D12() || !streamline->featureDLSS || streamline->featureDLSSG) return;
		if (!StreamlineWrapsNonDLSSGPresenters()) {
			logger::info("[DX12SwapChain] External FG presenter is not wrapped by Streamline (bStreamlineWrapAllFG=0)");
			return;
		}

		// The external SDK creates the physical swapchain on a native factory.
		// Wrap the final chain once so DLSS SR gets Streamline's per-frame
		// cleanup, with the external SDK still responsible for interpolation.
		if (!LogStreamlineProxy(streamline, "external-owner", a_chain.get()) &&
			!UpgradeSwapChainForStreamline(streamline, a_chain)) {
			logger::warn("[DX12SwapChain] Streamline Present hooks unavailable for DLSS SR on the external FG swapchain");
		}
	}

	template <class T>
	winrt::com_ptr<T> WithoutStreamlineProxy(Streamline* streamline, T* object)
	{
		winrt::com_ptr<T> result;
		result.copy_from(object);
		if (!object || !streamline || !streamline->slGetNativeInterface) return result;
		void* raw = nullptr;
		const auto status = streamline->slGetNativeInterface(object, &raw);
		if (status != sl::Result::eOk || !raw) {
			logger::error("[DX12SwapChain] Cannot obtain base interface for FidelityFX: {}", magic_enum::enum_name(status));
			DX::ThrowIfFailed(E_NOINTERFACE);
		}
		winrt::com_ptr<IUnknown> owner;
		owner.attach(static_cast<IUnknown*>(raw));
		result = owner.as<T>();
		// Only remove SL's layer. ReShade's device/queue/factory wrappers must
		// remain, so its add-ons still run on the SDK's physical Present chain.
		return result;
	}

	DXGI_SWAP_CHAIN_DESC1 MakeSwapChainDescFromWindow(const DXGI_SWAP_CHAIN_DESC& a_swapChainDesc, BOOL a_allowTearing, bool a_applicationWaitable)
	{
		DXGI_SWAP_CHAIN_DESC1 desc{};
		desc.BufferCount = kDX12FrameCount;
		desc.Width = a_swapChainDesc.BufferDesc.Width;
		desc.Height = a_swapChainDesc.BufferDesc.Height;
		desc.Format = a_swapChainDesc.BufferDesc.Format;
		desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
		desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
		desc.Flags = a_applicationWaitable ? DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT : 0;
		desc.SampleDesc.Count = 1;

		RECT clientRect{};
		if (a_swapChainDesc.OutputWindow && GetClientRect(a_swapChainDesc.OutputWindow, &clientRect)) {
			const auto clientWidth = static_cast<UINT>(std::max<LONG>(0, clientRect.right - clientRect.left));
			const auto clientHeight = static_cast<UINT>(std::max<LONG>(0, clientRect.bottom - clientRect.top));
			if (clientWidth > 0 && clientHeight > 0) {
				desc.Width = clientWidth;
				desc.Height = clientHeight;
			}
		}

		if (a_allowTearing) {
			desc.Flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
		}

		return desc;
	}

}

D3D11D3D12SharedTexture::D3D11D3D12SharedTexture(const D3D11_TEXTURE2D_DESC& a_desc, ID3D11Device* a_d3d11Device, ID3D12Device* a_d3d12Device)
{
	auto desc = a_desc;
	desc.MiscFlags |= D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
	DX::ThrowIfFailed(a_d3d11Device->CreateTexture2D(&desc, nullptr, resource11.put()));

	winrt::com_ptr<IDXGIResource1> dxgiResource;
	DX::ThrowIfFailed(resource11->QueryInterface(IID_PPV_ARGS(dxgiResource.put())));

	winrt::handle sharedHandle;
	DX::ThrowIfFailed(dxgiResource->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, sharedHandle.put()));
	DX::ThrowIfFailed(a_d3d12Device->OpenSharedHandle(sharedHandle.get(), IID_PPV_ARGS(resource12.put())));
}

DXGISwapChainProxy::DXGISwapChainProxy(IDXGISwapChain4* a_swapChain)
{
	swapChain.copy_from(a_swapChain);
}

void DXGISwapChainProxy::SetSwapChain(IDXGISwapChain4* a_swapChain)
{
	winrt::com_ptr<IDXGISwapChain4> replacement;
	replacement.copy_from(a_swapChain);
	std::scoped_lock lock(backendMutex);
	std::swap(swapChain, replacement);
}

DXGISwapChainProxy::BackendUse::BackendUse(DXGISwapChainProxy& a_owner) : owner(a_owner)
{
	std::scoped_lock lock(owner.backendMutex);
	backend = owner.swapChain;
	if (backend) ++owner.backendCalls;
}

DXGISwapChainProxy::BackendUse::~BackendUse()
{
	if (!backend) return;
	// A wrapper may execute code from Release. Keep the lease counted until it returns.
	backend = nullptr;
	std::scoped_lock lock(owner.backendMutex);
	--owner.backendCalls;
}

bool DXGISwapChainProxy::TryDetachBackend()
{
	winrt::com_ptr<IDXGISwapChain4> retired;
	std::scoped_lock lock(backendMutex);
	if (backendCalls != 0 || !swapChain) return false;
	retired = std::move(swapChain);
	return true;
}

ULONG STDMETHODCALLTYPE DXGISwapChainProxy::AddRef()
{
	return ++refCount;
}

ULONG STDMETHODCALLTYPE DXGISwapChainProxy::Release()
{
	const auto refs = --refCount;
	if (refs == 0) {
		delete this;
	}
	return refs;
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::QueryInterface(REFIID riid, void** ppvObj)
{
	if (!ppvObj) {
		return E_POINTER;
	}

	*ppvObj = nullptr;
	if (riid == __uuidof(IUnknown) ||
		riid == __uuidof(IDXGIObject) ||
		riid == __uuidof(IDXGIDeviceSubObject) ||
		riid == __uuidof(IDXGISwapChain) ||
		riid == __uuidof(IDXGISwapChain1) ||
		riid == __uuidof(IDXGISwapChain2) ||
		riid == __uuidof(IDXGISwapChain3) ||
		riid == __uuidof(IDXGISwapChain4)) {
		*ppvObj = static_cast<IDXGISwapChain4*>(this);
		AddRef();
		return S_OK;
	}

	return WithBackend(E_NOINTERFACE, [&](auto* backend) { return backend->QueryInterface(riid, ppvObj); });
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::SetPrivateData(REFGUID Name, UINT DataSize, const void* pData) { return WithBackend(DXGI_ERROR_NOT_CURRENTLY_AVAILABLE, [&](auto* backend) { return backend->SetPrivateData(Name, DataSize, pData); }); }
HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::SetPrivateDataInterface(REFGUID Name, const IUnknown* pUnknown) { return WithBackend(DXGI_ERROR_NOT_CURRENTLY_AVAILABLE, [&](auto* backend) { return backend->SetPrivateDataInterface(Name, pUnknown); }); }
HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetPrivateData(REFGUID Name, UINT* pDataSize, void* pData) { return WithBackend(DXGI_ERROR_NOT_CURRENTLY_AVAILABLE, [&](auto* backend) { return backend->GetPrivateData(Name, pDataSize, pData); }); }
HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetParent(REFIID riid, void** ppParent) { return WithBackend(DXGI_ERROR_NOT_CURRENTLY_AVAILABLE, [&](auto* backend) { return backend->GetParent(riid, ppParent); }); }
HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetDevice(REFIID riid, void** ppDevice) { return WithBackend(DXGI_ERROR_NOT_CURRENTLY_AVAILABLE, [&](auto*) { return DX12SwapChain::GetSingleton()->GetDevice(riid, ppDevice); }); }
HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::Present(UINT SyncInterval, UINT Flags) { return WithBackend(DXGI_ERROR_NOT_CURRENTLY_AVAILABLE, [&](auto*) { return DX12SwapChain::GetSingleton()->Present(SyncInterval, Flags); }); }
HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetBuffer(UINT Buffer, REFIID riid, void** ppSurface) { return WithBackend(DXGI_ERROR_NOT_CURRENTLY_AVAILABLE, [&](auto*) { return DX12SwapChain::GetSingleton()->GetBuffer(Buffer, riid, ppSurface); }); }
HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::SetFullscreenState(BOOL Fullscreen, IDXGIOutput* pTarget) { return WithBackend(DXGI_ERROR_NOT_CURRENTLY_AVAILABLE, [&](auto*) { return DX12SwapChain::GetSingleton()->SetFullscreenState(Fullscreen, pTarget); }); }
HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetFullscreenState(BOOL* pFullscreen, IDXGIOutput** ppTarget) { return WithBackend(DXGI_ERROR_NOT_CURRENTLY_AVAILABLE, [&](auto* backend) { return backend->GetFullscreenState(pFullscreen, ppTarget); }); }

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetDesc(DXGI_SWAP_CHAIN_DESC* pDesc)
{
	if (!pDesc) {
		return E_POINTER;
	}

	DXGI_SWAP_CHAIN_DESC1 desc1{};
	DXGI_SWAP_CHAIN_FULLSCREEN_DESC fullscreenDesc{};
	HWND hwnd = nullptr;
	BackendUse use(*this);
	if (!use.Get()) return DXGI_ERROR_NOT_CURRENTLY_AVAILABLE;
	if (const auto hr = GetDesc1(&desc1); FAILED(hr)) return hr;
	std::ignore = GetFullscreenDesc(&fullscreenDesc);
	std::ignore = GetHwnd(&hwnd);

	pDesc->BufferDesc.Width = desc1.Width;
	pDesc->BufferDesc.Height = desc1.Height;
	pDesc->BufferDesc.RefreshRate = fullscreenDesc.RefreshRate;
	pDesc->BufferDesc.Format = desc1.Format;
	pDesc->BufferDesc.ScanlineOrdering = fullscreenDesc.ScanlineOrdering;
	pDesc->BufferDesc.Scaling = fullscreenDesc.Scaling;
	pDesc->SampleDesc = desc1.SampleDesc;
	pDesc->BufferUsage = desc1.BufferUsage;
	pDesc->BufferCount = desc1.BufferCount;
	pDesc->OutputWindow = hwnd;
	pDesc->Windowed = TRUE;
	pDesc->SwapEffect = desc1.SwapEffect;
	pDesc->Flags = desc1.Flags;
	return S_OK;
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::ResizeBuffers(UINT BufferCount, UINT Width, UINT Height, DXGI_FORMAT NewFormat, UINT SwapChainFlags)
{
	return WithBackend(DXGI_ERROR_NOT_CURRENTLY_AVAILABLE, [&](auto*) { return DX12SwapChain::GetSingleton()->ResizeBuffers(BufferCount, Width, Height, NewFormat, SwapChainFlags); });
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::ResizeTarget(const DXGI_MODE_DESC* pNewTargetParameters) { return WithBackend(DXGI_ERROR_NOT_CURRENTLY_AVAILABLE, [&](auto*) { return DX12SwapChain::GetSingleton()->ResizeTarget(pNewTargetParameters); }); }
HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetContainingOutput(IDXGIOutput** ppOutput) { return WithBackend(DXGI_ERROR_NOT_CURRENTLY_AVAILABLE, [&](auto* backend) { return backend->GetContainingOutput(ppOutput); }); }
HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetFrameStatistics(DXGI_FRAME_STATISTICS* pStats) { return WithBackend(DXGI_ERROR_NOT_CURRENTLY_AVAILABLE, [&](auto* backend) { return backend->GetFrameStatistics(pStats); }); }
HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetLastPresentCount(UINT* pLastPresentCount) { return WithBackend(DXGI_ERROR_NOT_CURRENTLY_AVAILABLE, [&](auto* backend) { return backend->GetLastPresentCount(pLastPresentCount); }); }
HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetDesc1(DXGI_SWAP_CHAIN_DESC1* pDesc)
{
	const auto result = WithBackend(DXGI_ERROR_NOT_CURRENTLY_AVAILABLE, [&](auto* backend) { return backend->GetDesc1(pDesc); });
	const auto& domain = ENBRenderDomain::Get();
	if (SUCCEEDED(result) && pDesc && domain.Active()) {
		pDesc->Width = domain.Width();
		pDesc->Height = domain.Height();
		// The game-facing proxy has all three views owned by RendererWindow.
		// WindowSizeChanged releases RTV/SRV/UAV without null checks.
		pDesc->BufferUsage |= DXGI_USAGE_SHADER_INPUT | DXGI_USAGE_UNORDERED_ACCESS;
	}
	return result;
}
HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetFullscreenDesc(DXGI_SWAP_CHAIN_FULLSCREEN_DESC* pDesc) { return WithBackend(DXGI_ERROR_NOT_CURRENTLY_AVAILABLE, [&](auto* backend) { return backend->GetFullscreenDesc(pDesc); }); }
HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetHwnd(HWND* pHwnd) { return WithBackend(DXGI_ERROR_NOT_CURRENTLY_AVAILABLE, [&](auto* backend) { return backend->GetHwnd(pHwnd); }); }
HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetCoreWindow(REFIID refiid, void** ppUnk) { return WithBackend(DXGI_ERROR_NOT_CURRENTLY_AVAILABLE, [&](auto* backend) { return backend->GetCoreWindow(refiid, ppUnk); }); }
HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::Present1(UINT SyncInterval, UINT PresentFlags, const DXGI_PRESENT_PARAMETERS*) { return Present(SyncInterval, PresentFlags); }
BOOL STDMETHODCALLTYPE DXGISwapChainProxy::IsTemporaryMonoSupported() { return WithBackend(FALSE, [](auto* backend) { return backend->IsTemporaryMonoSupported(); }); }
HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetRestrictToOutput(IDXGIOutput** ppRestrictToOutput) { return WithBackend(DXGI_ERROR_NOT_CURRENTLY_AVAILABLE, [&](auto* backend) { return backend->GetRestrictToOutput(ppRestrictToOutput); }); }
HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::SetBackgroundColor(const DXGI_RGBA* pColor) { return WithBackend(DXGI_ERROR_NOT_CURRENTLY_AVAILABLE, [&](auto* backend) { return backend->SetBackgroundColor(pColor); }); }
HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetBackgroundColor(DXGI_RGBA* pColor) { return WithBackend(DXGI_ERROR_NOT_CURRENTLY_AVAILABLE, [&](auto* backend) { return backend->GetBackgroundColor(pColor); }); }
HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::SetRotation(DXGI_MODE_ROTATION Rotation) { return WithBackend(DXGI_ERROR_NOT_CURRENTLY_AVAILABLE, [&](auto* backend) { return backend->SetRotation(Rotation); }); }
HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetRotation(DXGI_MODE_ROTATION* pRotation) { return WithBackend(DXGI_ERROR_NOT_CURRENTLY_AVAILABLE, [&](auto* backend) { return backend->GetRotation(pRotation); }); }
HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::SetSourceSize(UINT Width, UINT Height)
{
	const auto& domain = ENBRenderDomain::Get();
	if (domain.Active()) {
		return Width == domain.Width() && Height == domain.Height() ? S_OK : E_INVALIDARG;
	}
	return WithBackend(DXGI_ERROR_NOT_CURRENTLY_AVAILABLE, [&](auto* backend) { return backend->SetSourceSize(Width, Height); });
}
HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetSourceSize(UINT* pWidth, UINT* pHeight)
{
	const auto& domain = ENBRenderDomain::Get();
	if (domain.Active()) {
		if (!pWidth || !pHeight) {
			return E_POINTER;
		}
		*pWidth = domain.Width();
		*pHeight = domain.Height();
		return S_OK;
	}
	return WithBackend(DXGI_ERROR_NOT_CURRENTLY_AVAILABLE, [&](auto* backend) { return backend->GetSourceSize(pWidth, pHeight); });
}
HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::SetMaximumFrameLatency(UINT MaxLatency) { return WithBackend(DXGI_ERROR_NOT_CURRENTLY_AVAILABLE, [&](auto* backend) { return backend->SetMaximumFrameLatency(MaxLatency); }); }
HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetMaximumFrameLatency(UINT* pMaxLatency) { return WithBackend(DXGI_ERROR_NOT_CURRENTLY_AVAILABLE, [&](auto* backend) { return backend->GetMaximumFrameLatency(pMaxLatency); }); }
HANDLE STDMETHODCALLTYPE DXGISwapChainProxy::GetFrameLatencyWaitableObject() { return WithBackend(HANDLE{}, [](auto* backend) { return backend->GetFrameLatencyWaitableObject(); }); }
HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::SetMatrixTransform(const DXGI_MATRIX_3X2_F* pMatrix) { return WithBackend(DXGI_ERROR_NOT_CURRENTLY_AVAILABLE, [&](auto* backend) { return backend->SetMatrixTransform(pMatrix); }); }
HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetMatrixTransform(DXGI_MATRIX_3X2_F* pMatrix) { return WithBackend(DXGI_ERROR_NOT_CURRENTLY_AVAILABLE, [&](auto* backend) { return backend->GetMatrixTransform(pMatrix); }); }
UINT STDMETHODCALLTYPE DXGISwapChainProxy::GetCurrentBackBufferIndex() { return WithBackend(0u, [](auto* backend) { return backend->GetCurrentBackBufferIndex(); }); }
HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::CheckColorSpaceSupport(DXGI_COLOR_SPACE_TYPE ColorSpace, UINT* pColorSpaceSupport) { return WithBackend(DXGI_ERROR_NOT_CURRENTLY_AVAILABLE, [&](auto* backend) { return backend->CheckColorSpaceSupport(ColorSpace, pColorSpaceSupport); }); }
HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::SetColorSpace1(DXGI_COLOR_SPACE_TYPE ColorSpace) { return WithBackend(DXGI_ERROR_NOT_CURRENTLY_AVAILABLE, [&](auto* backend) { return backend->SetColorSpace1(ColorSpace); }); }

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::ResizeBuffers1(UINT BufferCount, UINT Width, UINT Height, DXGI_FORMAT Format, UINT SwapChainFlags, const UINT* pCreationNodeMask, IUnknown* const* ppPresentQueue)
{
	return WithBackend(DXGI_ERROR_NOT_CURRENTLY_AVAILABLE, [&](auto*) { return DX12SwapChain::GetSingleton()->ResizeBuffers1(BufferCount, Width, Height, Format, SwapChainFlags, pCreationNodeMask, ppPresentQueue); });
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::SetHDRMetaData(DXGI_HDR_METADATA_TYPE Type, UINT Size, void* pMetaData) { return WithBackend(DXGI_ERROR_NOT_CURRENTLY_AVAILABLE, [&](auto* backend) { return backend->SetHDRMetaData(Type, Size, pMetaData); }); }

void DX12SwapChain::CreateD3D12Device(IDXGIAdapter* a_adapter, Streamline* a_streamline)
{
	DX::ThrowIfFailed(D3D12CreateDevice(a_adapter, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(d3d12Device.put())));
	RTX40MFGUnlock::ObserveD3D12Device(d3d12Device.get());

	if (a_streamline && a_streamline->slSetD3DDevice) {
		if (SL_FAILED(result, a_streamline->slSetD3DDevice(d3d12Device.get()))) {
			logger::warn("[DX12SwapChain] slSetD3DDevice(D3D12) failed: {}", magic_enum::enum_name(result));
		}
	}
	RTX40MFGUnlock::PatchLoadedModules();

	ID3D12Device* deviceForQueue = d3d12Device.get();
	if (a_streamline && a_streamline->slUpgradeInterface) {
		if (SL_FAILED(result, a_streamline->slUpgradeInterface(reinterpret_cast<void**>(&deviceForQueue)))) {
			logger::warn("[DX12SwapChain] Could not upgrade D3D12 device for Streamline: {}", magic_enum::enum_name(result));
			deviceForQueue = d3d12Device.get();
		}
	}

	if (deviceForQueue == d3d12Device.get()) {
		proxyD3D12Device.copy_from(d3d12Device.get());
	} else {
		proxyD3D12Device.attach(deviceForQueue);
	}

	D3D12_COMMAND_QUEUE_DESC queueDesc{};
	queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
	queueDesc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;

	DX::ThrowIfFailed(proxyD3D12Device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(commandQueue.put())));
	LARGE_INTEGER qpc{};
	if (QueryPerformanceFrequency(&qpc)) qpcFrequency = static_cast<uint64_t>(qpc.QuadPart);
	if (FAILED(commandQueue->GetTimestampFrequency(&gpuTimestampFrequency))) gpuTimestampFrequency = 0;
	if (qpcFrequency && gpuTimestampFrequency) {
		D3D12_QUERY_HEAP_DESC queryDesc{};
		queryDesc.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
		queryDesc.Count = kCommandContextCount;
		if (FAILED(d3d12Device->CreateQueryHeap(&queryDesc, IID_PPV_ARGS(latencyQueryHeap.put())))) {
			latencyQueryHeap = nullptr;
		}
	}
	logger::info("[DX12SwapChain] D3D12 command queue created via {} device: queue={}", proxyD3D12Device.get() == d3d12Device.get() ? "native" : "Streamline proxy", static_cast<void*>(commandQueue.get()));
	LogStreamlineProxy(a_streamline, "d3d12Device", d3d12Device.get());
	LogStreamlineProxy(a_streamline, "deviceForQueue", proxyD3D12Device.get());
	LogStreamlineProxy(a_streamline, "commandQueue", commandQueue.get());
	ID3D12CommandQueue_Wait_KeepStreamlineFences::Install(commandQueue.get());

	for (auto& context : commandContexts) {
		DX::ThrowIfFailed(d3d12Device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(context.allocator.put())));
		DX::ThrowIfFailed(d3d12Device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, context.allocator.get(), nullptr, IID_PPV_ARGS(context.list.put())));
		DX::ThrowIfFailed(context.list->Close());
		if (latencyQueryHeap) {
			const auto heap = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_READBACK);
			const auto desc = CD3DX12_RESOURCE_DESC::Buffer(sizeof(uint64_t));
			if (FAILED(d3d12Device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
				D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(context.latencyReadback.put())))) {
				latencyQueryHeap = nullptr;
			}
		}
	}
}

void DX12SwapChain::CreateSwapChain(IDXGIFactory5* a_dxgiFactory, const DXGI_SWAP_CHAIN_DESC& a_swapChainDesc, Streamline* a_streamline, bool a_useFidelityFXFrameGeneration)
{
	if (!swapChainProxy) {
		presentationFactory.copy_from(a_dxgiFactory);
		originalPresentationDesc = a_swapChainDesc;
	}
	presentPacing.Reset();
	hwnd = a_swapChainDesc.OutputWindow;
	ReShadeDepth::SetOutputWindow(hwnd);
	BOOL allowTearing = FALSE;
	std::ignore = a_dxgiFactory->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allowTearing, sizeof(allowTearing));

	// SL owns queue pacing when its DLSS-G plugin is loaded, even with FG Off.
	// Requesting the waitable flag instead transfers that responsibility to us
	// in SL 2.14+. Check plugin loading, not the user's current FG setting.
	bool streamlinePacing = a_streamline && a_streamline->UsesD3D12() && a_streamline->featureDLSSG;
	if (a_streamline && a_streamline->UsesD3D12() && a_streamline->slIsFeatureLoaded) {
		bool loaded = false;
		if (a_streamline->slIsFeatureLoaded(sl::kFeatureDLSS_G, loaded) == sl::Result::eOk) {
			streamlinePacing = loaded;
		}
	}
	applicationFrameLatencyWaitable = !streamlinePacing;
	swapChainDesc = MakeSwapChainDescFromWindow(a_swapChainDesc, allowTearing, applicationFrameLatencyWaitable);

	IDXGIFactory5* factoryForSwapChain = a_dxgiFactory;
	winrt::com_ptr<IDXGIFactory5> upgradedFactory;
	if (a_streamline && a_streamline->slUpgradeInterface) {
		if (SL_FAILED(result, a_streamline->slUpgradeInterface(reinterpret_cast<void**>(&factoryForSwapChain)))) {
			logger::warn("[DX12SwapChain] Could not upgrade DXGI factory for Streamline: {}", magic_enum::enum_name(result));
			factoryForSwapChain = a_dxgiFactory;
		}
	}

	if (factoryForSwapChain == a_dxgiFactory) {
		upgradedFactory.copy_from(a_dxgiFactory);
	} else {
		upgradedFactory.attach(factoryForSwapChain);
	}

	fidelityFXFrameGenerationSwapChainAllowed = a_useFidelityFXFrameGeneration;
	if (fidelityFXFrameGenerationSwapChainAllowed) {
		logger::info("[DX12SwapChain] FidelityFX frame generation swapchain will be created during swapchain initialization");
	}
	auto useFidelityFXForFP16 = [&](ULONG a_remainingReferences) {
		const bool wasDLSSG = Upscaling::GetSingleton()->GetFGProvider() == Upscaling::FGProvider::DLSSG;
		if (wasDLSSG && a_streamline) {
			// Remove DLSS-G's Present hooks before creating the FSR-owned chain.
			// At this point no application Present has run on the discarded chain.
			if (streamlinePacing &&
				(a_remainingReferences != 0 || !a_streamline->slSetFeatureLoaded ||
					a_streamline->slSetFeatureLoaded(sl::kFeatureDLSS_G, false) != sl::Result::eOk)) {
				logger::error("[DX12SwapChain] Cannot safely disable DLSS-G hooks for FP16 FSR fallback");
				DX::ThrowIfFailed(DXGI_ERROR_UNSUPPORTED);
			}
			a_streamline->dlssgBlockedByFP16Output = true;
			a_streamline->featureDLSSG = false;
			a_streamline->dlssgActive = false;
		}
		streamlinePacing = false;
		applicationFrameLatencyWaitable = true;
		fidelityFXFrameGenerationSwapChainAllowed = true;
		swapChainDesc.Flags |= DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
		Upscaling::GetSingleton()->UseFSRFGFallback();
	};
	// The requested format may already be FP16 (without an interception retry).
	// Select the compatible owner before the first SDK swapchain creation.
	if (swapChainDesc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT &&
		(Upscaling::GetSingleton()->GetFGProvider() == Upscaling::FGProvider::DLSSG ||
			Upscaling::GetSingleton()->GetFGProvider() == Upscaling::FGProvider::XeSS)) {
		useFidelityFXForFP16(0);
	}

	// Negotiate before exposing any game-facing buffers/views. Every retry must
	// re-enter the same SDK creation path, not just wrap an already-created chain.
	for (UINT attempt = 0; attempt < 3; ++attempt) {
		SwapChainCreationObserver::Scope observation(hwnd);
		const auto requestedFormat = swapChainDesc.Format;
		if (!swapChain) {
			if (Upscaling::GetSingleton()->GetFGProvider() == Upscaling::FGProvider::XeSS) {
				auto factory = WithoutStreamlineProxy(Streamline::GetSingleton(), a_dxgiFactory);
				auto queue = WithoutStreamlineProxy(Streamline::GetSingleton(), commandQueue.get());
				auto xeDesc = swapChainDesc;
				xeDesc.Flags &= ~DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
				if (XeSS::GetSingleton()->CreateSwapChain(d3d12Device.get(), factory.get(), queue.get(),
						hwnd, xeDesc, swapChain.put())) {
					swapChainDesc = xeDesc;
					applicationFrameLatencyWaitable = false;
				} else {
					Upscaling::GetSingleton()->DisableFGProvider();
				}
			}
			if (fidelityFXFrameGenerationSwapChainAllowed) {
				DXGI_SWAP_CHAIN_FULLSCREEN_DESC fullscreenDesc{};
				fullscreenDesc.RefreshRate = a_swapChainDesc.BufferDesc.RefreshRate;
				fullscreenDesc.ScanlineOrdering = a_swapChainDesc.BufferDesc.ScanlineOrdering;
				fullscreenDesc.Scaling = a_swapChainDesc.BufferDesc.Scaling;
				fullscreenDesc.Windowed = a_swapChainDesc.Windowed;

				IDXGISwapChain4* fidelityFXSwapChain = nullptr;
				// FSR owns presentation. Passing an SL factory AND upgrading FSR's
				// returned chain creates SL(FSR(SL(ReShade(DXGI)))); both SL chains
				// then compete for its single-chain Present tracker and tag lifetime.
				auto fidelityFXFactory = WithoutStreamlineProxy(Streamline::GetSingleton(), a_dxgiFactory);
				auto fidelityFXQueue = WithoutStreamlineProxy(Streamline::GetSingleton(), commandQueue.get());
				// FSR exposes its own application waitable object. Keep this request
				// separate so a failed FSR creation cannot change the SL fallback.
				auto fidelityFXDesc = swapChainDesc;
				fidelityFXDesc.Flags |= DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
				if (FidelityFX::GetSingleton()->CreateFrameGenerationSwapChainForHwnd(
						fidelityFXFactory.get(),
						a_swapChainDesc.OutputWindow,
						&fidelityFXDesc,
						&fullscreenDesc,
						fidelityFXQueue.get(),
						&fidelityFXSwapChain) &&
					fidelityFXSwapChain) {
					swapChain.attach(fidelityFXSwapChain);
					applicationFrameLatencyWaitable = true;
					swapChainDesc = fidelityFXDesc;
					logger::info("[DX12SwapChain] FidelityFX frame generation swapchain created for hwnd: swapchain={}", static_cast<void*>(swapChain.get()));
				} else {
					if (fidelityFXSwapChain) {
						fidelityFXSwapChain->Release();
					}
					fidelityFXFrameGenerationSwapChainAllowed = false;
					Upscaling::GetSingleton()->DisableFGProvider();
					logger::warn("[DX12SwapChain] FidelityFX frame generation swapchain creation failed; falling back to a regular D3D12 swapchain");
				}
			}

			if (!swapChain) {
				winrt::com_ptr<IDXGISwapChain1> swapChain1;
				if (Upscaling::GetSingleton()->GetFGProvider() == Upscaling::FGProvider::DLSSG) {
					DX::ThrowIfFailed(upgradedFactory->CreateSwapChainForHwnd(commandQueue.get(), a_swapChainDesc.OutputWindow, &swapChainDesc, nullptr, nullptr, swapChain1.put()));
				} else {
					auto factory = WithoutStreamlineProxy(Streamline::GetSingleton(), a_dxgiFactory);
					auto queue = WithoutStreamlineProxy(Streamline::GetSingleton(), commandQueue.get());
					DX::ThrowIfFailed(factory->CreateSwapChainForHwnd(queue.get(), hwnd, &swapChainDesc, nullptr, nullptr, swapChain1.put()));
				}
				DX::ThrowIfFailed(swapChain1->QueryInterface(IID_PPV_ARGS(swapChain.put())));
			}
		}

		const bool externalOwner = FidelityFX::GetSingleton()->IsFrameGenerationSwapChainActive() || XeSS::GetSingleton()->OwnsSwapChain() ||
			Upscaling::GetSingleton()->GetFGProvider() != Upscaling::FGProvider::DLSSG;
		logger::info("[DX12SwapChain] Swapchain presentation owner={} swapchain={}", Upscaling::GetSingleton()->GetFGProviderName(), static_cast<void*>(swapChain.get()));
		LogStreamlineProxy(a_streamline, "dxgiFactory", a_dxgiFactory);
		LogStreamlineProxy(a_streamline, "factoryForSwapChain", externalOwner ? a_dxgiFactory : upgradedFactory.get());
		auto swapChainIsStreamlineProxy = LogStreamlineProxy(a_streamline, "swapChain", swapChain.get());
		if (!externalOwner && !swapChainIsStreamlineProxy) {
			swapChainIsStreamlineProxy = UpgradeSwapChainForStreamline(a_streamline, swapChain);
		}
		if (!externalOwner && !swapChainIsStreamlineProxy) {
			logger::warn("[DX12SwapChain] D3D12 swapchain is not a Streamline proxy; DLSS-G Present interception may not run on this swapchain");
		}
		DXGI_SWAP_CHAIN_DESC1 actual{};
		DX::ThrowIfFailed(swapChain->GetDesc1(&actual));
		const auto observed = observation.Result();
		if (observed) {
			actual = *observed;
		} else if (a_streamline && a_streamline->slGetNativeInterface) {
			void* raw = nullptr;
			if (a_streamline->slGetNativeInterface(swapChain.get(), &raw) == sl::Result::eOk && raw) {
				winrt::com_ptr<IUnknown> owner;
				owner.attach(static_cast<IUnknown*>(raw));
				winrt::com_ptr<IDXGISwapChain1> native;
				if (SUCCEEDED(owner->QueryInterface(IID_PPV_ARGS(native.put())))) {
					DX::ThrowIfFailed(native->GetDesc1(&actual));
					winrt::com_ptr<ID3D12Resource> buffer;
					DX::ThrowIfFailed(native->GetBuffer(0, IID_PPV_ARGS(buffer.put())));
					actual.Format = buffer->GetDesc().Format;
				}
			}
		}
		DXGI_FORMAT applicationFormat;
		{
			winrt::com_ptr<ID3D12Resource> buffer;
			DX::ThrowIfFailed(swapChain->GetBuffer(0, IID_PPV_ARGS(buffer.put())));
			applicationFormat = buffer->GetDesc().Format;
		}
		logger::info("[DX12SwapChain] Creation validation attempt={} requested={} application={} output={} observedByReShade={}",
			attempt + 1, static_cast<uint32_t>(requestedFormat), static_cast<uint32_t>(applicationFormat),
			static_cast<uint32_t>(actual.Format), observed.has_value());
		const bool switchToFSRFG = actual.Format == DXGI_FORMAT_R16G16B16A16_FLOAT &&
			(Upscaling::GetSingleton()->GetFGProvider() == Upscaling::FGProvider::DLSSG ||
				Upscaling::GetSingleton()->GetFGProvider() == Upscaling::FGProvider::XeSS);
		if (requestedFormat == actual.Format && applicationFormat == actual.Format && !switchToFSRFG) {
			break;
		}
		// No Present or application work has used this chain yet. Destroy the FSR
		// owner too; keeping its context would bypass creation on the next attempt.
		if (FidelityFX::GetSingleton()->IsFrameGenerationSwapChainActive()) {
			FidelityFX::GetSingleton()->DestroyFrameGenerationResources();
		}
		auto* discardedChain = swapChain.detach();
		const auto remainingReferences = discardedChain->Release();
		if (XeSS::GetSingleton()->OwnsSwapChain() && !XeSS::GetSingleton()->DestroyFG()) DX::ThrowIfFailed(E_FAIL);
		if (switchToFSRFG) {
			useFidelityFXForFP16(remainingReferences);
			logger::info("[DX12SwapChain] FP16 output: recreating with FidelityFX FG swapchain.");
		}
		if (attempt == 2 || actual.Format == DXGI_FORMAT_UNKNOWN) {
			logger::error("[DX12SwapChain] Output format did not converge; refusing incompatible interop buffers");
			DX::ThrowIfFailed(DXGI_ERROR_UNSUPPORTED);
		}
		// Carry the resulting surface settings back into the SDK's initial request.
		// BufferCount and Flags belong to the outer application pacing contract:
		// copying the SDK's expanded physical count/flags would expand them again.
		const auto applicationBufferCount = swapChainDesc.BufferCount;
		const auto applicationFlags = swapChainDesc.Flags;
		swapChainDesc = actual;
		swapChainDesc.BufferCount = applicationBufferCount;
		swapChainDesc.Flags = applicationFlags;
		if (switchToFSRFG) swapChainDesc.Flags |= DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
		logger::info("[DX12SwapChain] Recreating through SDK with negotiated format={}", static_cast<uint32_t>(swapChainDesc.Format));
	}
	if (FidelityFX::GetSingleton()->IsFrameGenerationSwapChainActive() || XeSS::GetSingleton()->OwnsSwapChain()) {
		EnableStreamlinePresentForExternalFG(swapChain);
	}
	ConfigureFrameLatency();
	RefreshBackBuffers();
	frameIndex = swapChain->GetCurrentBackBufferIndex();
	if (!swapChainProxy) swapChainProxy = new DXGISwapChainProxy(swapChain.get());
	desktopRefreshHz = QueryDesktopRefreshHz(swapChain.get());
	if (desktopRefreshHz <= 0.0 &&
		a_swapChainDesc.BufferDesc.RefreshRate.Numerator != 0 &&
		a_swapChainDesc.BufferDesc.RefreshRate.Denominator != 0) {
		desktopRefreshHz =
			static_cast<double>(a_swapChainDesc.BufferDesc.RefreshRate.Numerator) /
			static_cast<double>(a_swapChainDesc.BufferDesc.RefreshRate.Denominator);
	}

	logger::info(
		"[DX12SwapChain] Created D3D12 {} swapchain {}x{} format={} buffers={} flags={} desktopRefreshHz={:.3f}",
		Upscaling::GetSingleton()->GetFGProviderName(),
		swapChainDesc.Width,
		swapChainDesc.Height,
		static_cast<uint32_t>(swapChainDesc.Format),
		swapChainDesc.BufferCount,
		swapChainDesc.Flags,
		desktopRefreshHz);

	InstallWndProcHook(hwnd);
}

void DX12SwapChain::InstallWndProcHook(HWND a_hwnd)
{
	if (!a_hwnd || originalWndProc) {
		return;
	}

	SetLastError(0);
	const auto previous = SetWindowLongPtrW(a_hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(DX12SwapChainWndProc));
	if (previous == 0 && GetLastError() != 0) {
		logger::warn("[DX12SwapChain] Could not install PCL stats window proc hook: {}", GetLastError());
		return;
	}

	originalWndProc = reinterpret_cast<WNDPROC>(previous);
	InstallSideAimUnicodeWndProcCompatibility();
	logger::info("[DX12SwapChain] Installed PCL stats window proc hook");
}

LRESULT DX12SwapChain::CallOriginalWndProc(HWND a_hwnd, UINT a_msg, WPARAM a_wParam, LPARAM a_lParam) const
{
	if (originalWndProc) {
		return CallWindowProcW(originalWndProc, a_hwnd, a_msg, a_wParam, a_lParam);
	}
	return DefWindowProcW(a_hwnd, a_msg, a_wParam, a_lParam);
}

void DX12SwapChain::OnWindowMessage(UINT a_msg, WPARAM a_wParam, LPARAM)
{
	switch (a_msg) {
	case WM_SIZE:
		windowMinimized.store(a_wParam == SIZE_MINIMIZED, std::memory_order_release);
		windowStateDirty.store(true, std::memory_order_release);
		break;
	case WM_DISPLAYCHANGE:
	case WM_DPICHANGED:
		windowStateDirty.store(true, std::memory_order_release);
		break;
	default:
		break;
	}
}

void DX12SwapChain::SuspendTemporalFeatures(const char* a_reason)
{
	if (temporalFeaturesSuspended || deviceLost) {
		return;
	}

	auto* streamline = Streamline::GetSingleton();
	if (streamline->NeedsDLSSGPresentSafety()) {
		streamline->RequestDLSSGDisable();
	}
	if (!WaitForGPUIdle()) {
		return;
	}
	streamline->ApplyPendingDLSSGDisable();
	streamline->SuspendDLSSNR();
	ResetLatencyTelemetry();
	XeSS::GetSingleton()->DisableFG();
	XeSS::GetSingleton()->RequestReset();
	XeSS::GetSingleton()->ResetPacingHistory();
	Upscaling::GetSingleton()->OnD3D12TemporalSuspend();
	SetPresentOverride(nullptr);
	for (auto& context : commandContexts) {
		context.retainedPresentOverride = nullptr;
		context.screenshotInput.reset();
		context.screenshotOutput.reset();
	}
	temporalFeaturesSuspended = true;
	logger::info("[DX12SwapChain] Suspended temporal features reason={}", a_reason ? a_reason : "unknown");
}

void DX12SwapChain::ResumeTemporalFeatures()
{
	if (!temporalFeaturesSuspended || deviceLost) {
		return;
	}

	Streamline::GetSingleton()->ResumeDLSSNR();
	temporalFeaturesSuspended = false;
	logger::info("[DX12SwapChain] Resumed temporal features; next evaluation will reset history");
}

void DX12SwapChain::ProcessWindowStateTransition()
{
	const auto stateChanged = windowStateDirty.exchange(false, std::memory_order_acq_rel);
	const auto unavailable = IsWindowUnavailable();
	if (unavailable) {
		SuspendTemporalFeatures("minimized");
		return;
	}
	if (temporalFeaturesSuspended && stateChanged) {
		ResumeTemporalFeatures();
	}
}

void DX12SwapChain::ReleaseResizeDependentResources()
{
	frameWarp.ResetAfterIdle();
	frameWarpFence = 0;
	ReShadeDepth::ResetAfterIdle();
	EndNativeUI();
	NativeInterfaceUI::ReleaseResources();
	nativeUITexture = nullptr;
	nativeUIPassthrough = false;
	menuComposite = nullptr;
	menuComposite11.reset();
	menuOverlayView = nullptr;
	menuOverlayUAV = nullptr;
	menuCompositeShader = nullptr;
	menuComputeState = nullptr;
	menuOverlayTexture = nullptr;
	sceneUISRV = nullptr;
	interopReady = false;
	SetPresentOverride(nullptr);
	for (auto& staging : presentStaging) staging.reset();
	menuStaging.reset();
	menuStagingFenceValue = 0;
	for (auto& context : commandContexts) {
		context.retainedPresentOverride = nullptr;
		context.screenshotInput.reset();
		context.screenshotOutput.reset();
		context.fenceValue = 0;
	}
	for (auto& backBuffer : swapChainBuffers) {
		backBuffer = nullptr;
	}
	swapChainBufferProxy = nullptr;
	swapChainBufferProxyENB = nullptr;
	frameSlotFenceValues.fill(0);
	inputReuseFenceValues.fill(0);
	queuedReuseFenceValues.fill(0);
	for (auto& value : presentSlotFenceValues) value.store(0, std::memory_order_relaxed);
	inputsUsedAtPresent.fill(false);
}

void DX12SwapChain::RestoreResizeDependentResources(const char* a_context)
{
	try {
		std::ignore = swapChain->GetDesc1(&swapChainDesc);
		// SL can expose its internal waitable flag through GetDesc1. Preserve
		// the application's creation contract rather than adopting that flag.
		swapChainDesc.Flags &= ~DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
		if (applicationFrameLatencyWaitable) {
			swapChainDesc.Flags |= DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
		}
		RefreshBackBuffers();
		RecreateInteropTextures();
		frameIndex = swapChain->GetCurrentBackBufferIndex();
	} catch (const std::exception& e) {
		logger::error("[DX12SwapChain] {} resource restoration failed: {}", a_context, e.what());
	}
}

HRESULT DX12SwapChain::ResizeENBScene(uint32_t a_quality)
{
	auto& domain = ENBRenderDomain::Get();
	auto* data = RE::BSGraphics::GetRendererData();
	if (!data) { return E_UNEXPECTED; }
	auto* device = reinterpret_cast<ID3D11Device*>(data->device);
	auto* outerSwapChain = reinterpret_cast<IDXGISwapChain*>(data->renderWindow[0].swapChain);
	using CreateTargets = void (*)();
	// Verified OG/AE target-manager creation callback, not WindowSizeChanged.
	static REL::Relocation<CreateTargets*> createTargets{ REL::ID{ 1096254, 2666763 } };
	using DestroyTargets = void (*)(RE::BSGraphics::RenderTargetManager*);
	static REL::Relocation<DestroyTargets> destroyTargets{ REL::ID{ 456166, 2277229 } };
	using SetProperties = void (*)(RE::BSGraphics::RenderTargetManager*, const RE::BSGraphics::RenderTargetProperties&);
	static REL::Relocation<SetProperties> setProperties{ REL::ID{ 1453219, 2721521 } };
	if (!domain.Active() || !IsReady() || !swapChainBufferProxyENB || !device || !outerSwapChain || !*createTargets.get() || sceneResizeActive) {
		return E_UNEXPECTED;
	}
	if (Streamline::GetSingleton()->NeedsDLSSGPresentSafety() || FidelityFX::GetSingleton()->IsFrameGenerationEnabled()) {
		return DXGI_ERROR_WAS_STILL_DRAWING;
	}
	if (!WaitForInteropIdle()) { return DXGI_ERROR_DEVICE_REMOVED; }
	EndNativeUI();
	const auto oldQuality = domain.Quality();
	const auto oldWidth = domain.Width();
	const auto oldHeight = domain.Height();
	const auto extent = ENBRenderDomain::CalculateExtent(swapChainDesc.Width, swapChainDesc.Height, a_quality);
	ENBTiledLightingResize tiledLighting;
	// Reserve the full display extent on the first live transition, so later
	// quality changes need no further tiled-lighting allocation.
	const auto lightingResult = tiledLighting.Prepare(device, swapChainDesc.Width, swapChainDesc.Height);
	if (FAILED(lightingResult)) { return lightingResult; }
	try {
		D3D11_TEXTURE2D_DESC desc{};
		swapChainBufferProxyENB->resource11->GetDesc(&desc);
		desc.Width = extent.width;
		desc.Height = extent.height;
		// Allocate before modifying the active domain. Allocation failure leaves
		// the old scene, engine views, UI and presentation resources untouched.
		// Use the game-facing device so ENB registers the new texture's private
		// metadata, which its RTV/SRV creation then propagates to the views.
		// The raw device bypasses that registration; ENB's GetBuffer only forwards.
		pendingSceneProxy = std::make_unique<D3D11D3D12SharedTexture>(desc, device, d3d12Device.get());
	} catch (const std::exception& e) {
		logger::error("[ENB scene resize] Allocation failed: {}", e.what());
		return E_OUTOFMEMORY;
	}
	struct EndTransaction
	{
		bool& active;
		~EndTransaction() { active = false; }
	} transaction{ sceneResizeActive };
	sceneResizeActive = true;
	sceneResizeObserved = false;
	pendingSceneQuality = a_quality;
	auto* context = reinterpret_cast<ID3D11DeviceContext*>(data->context);
	context->ClearState();
	// This notifies the ENB wrapper only. The nested proxy call is handled by
	// the sceneResizeActive branch and does not resize the real swapchain.
	// ENB can reset AntTweakBar to the scene extent even though our native UI
	// texture survives. Invalidate its coordinate cache independently, including
	// failed resize / rollback attempts that may still touch ENB's GUI state.
	++enbSceneResizeGeneration;
	HRESULT result = outerSwapChain->ResizeBuffers(0, extent.width, extent.height, DXGI_FORMAT_UNKNOWN, swapChainDesc.Flags);
	if (SUCCEEDED(result) && !sceneResizeObserved) { result = E_UNEXPECTED; }
	winrt::com_ptr<ID3D11Texture2D> buffer;
	winrt::com_ptr<ID3D11RenderTargetView> rtv;
	winrt::com_ptr<ID3D11ShaderResourceView> srv;
	winrt::com_ptr<ID3D11UnorderedAccessView> uav;
	if (SUCCEEDED(result)) { result = outerSwapChain->GetBuffer(0, IID_PPV_ARGS(buffer.put())); }
	if (SUCCEEDED(result)) {
		D3D11_TEXTURE2D_DESC desc{};
		buffer->GetDesc(&desc);
		if (desc.Width != extent.width || desc.Height != extent.height) { result = E_UNEXPECTED; }
	}
	if (SUCCEEDED(result)) { result = device->CreateRenderTargetView(buffer.get(), nullptr, rtv.put()); }
	if (SUCCEEDED(result)) { result = device->CreateShaderResourceView(buffer.get(), nullptr, srv.put()); }
	if (SUCCEEDED(result)) { result = device->CreateUnorderedAccessView(buffer.get(), nullptr, uav.put()); }
	if (FAILED(result)) {
		// Restore ENB's descriptor/cache as well as the proxy if notification or
		// view creation failed. Do not destroy the game's still-valid scene RTs.
		if (sceneResizeObserved) {
			pendingSceneQuality = oldQuality;
			sceneResizeObserved = false;
			const auto rollback = outerSwapChain->ResizeBuffers(0, oldWidth, oldHeight, DXGI_FORMAT_UNKNOWN, swapChainDesc.Flags);
			if (!sceneResizeObserved) {
				pendingSceneProxy.swap(swapChainBufferProxyENB);
				domain.SetQuality(oldQuality, swapChainDesc.Width, swapChainDesc.Height);
			}
			logger::error("[ENB scene resize] Failed hr=0x{:08X}; rollback hr=0x{:08X}", static_cast<uint32_t>(result), static_cast<uint32_t>(rollback));
		}
		return result;
	}

	// After NR owns display-sized guides and a fixed-size network. A scene
	// quality change invalidates its history, not its allocations or feature.
	const bool preserveNativeNR = Upscaling::GetSingleton()->settings.dlssNRPosition == 1;
	Upscaling::GetSingleton()->DestroyUpscalingResources(preserveNativeNR, true);
	Streamline::GetSingleton()->DestroyDLSSResources(preserveNativeNR);
	logger::info("[DLSS-NR] Scene quality change: preserve-native-resources={}", preserveNativeNR);
	SetPresentOverride(nullptr);
	for (auto& command : commandContexts) { command.retainedPresentOverride = nullptr; }
	NativeInterfaceUI::ReleaseResources();
	sceneUISRV = nullptr;
	auto& windowTarget = data->renderWindow[0].swapChainRenderTarget;
	// RendererWindow owns the views; RT0 aliases them without another AddRef.
	// The backing texture is owned by the proxy (as in the native UI path).
	const auto oldTarget = windowTarget;
	windowTarget = {};
	windowTarget.texture = reinterpret_cast<REX::W32::ID3D11Texture2D*>(swapChainBufferProxyENB->resource11.get());
	windowTarget.rtView = reinterpret_cast<REX::W32::ID3D11RenderTargetView*>(rtv.detach());
	windowTarget.srView = reinterpret_cast<REX::W32::ID3D11ShaderResourceView*>(srv.detach());
	windowTarget.uaView = reinterpret_cast<REX::W32::ID3D11UnorderedAccessView*>(uav.detach());
	data->renderTargets[0] = windowTarget;
	auto* manager = Util::RenderTargetManager_GetSingleton();
	auto properties = manager->renderTargetData[0];
	properties.width = extent.width;
	properties.height = extent.height;
	setProperties(manager, properties);
	destroyTargets(manager);
	(*createTargets.get())();
	data->renderTargets[0] = windowTarget;
	domain.ApplySceneDimensions();
	tiledLighting.Commit();
	if (oldTarget.rtView) { oldTarget.rtView->Release(); }
	if (oldTarget.srView) { oldTarget.srView->Release(); }
	if (oldTarget.uaView) { oldTarget.uaView->Release(); }
	// Keep the former proxy alive until both APIs finish the rebuild work too.
	if (!WaitForInteropIdle()) {
		logger::error("[ENB scene resize] Post-rebuild GPU drain failed; retaining former proxy");
		return DXGI_ERROR_DEVICE_REMOVED;
	}
	pendingSceneProxy.reset();
	Streamline::GetSingleton()->RequestTemporalReset();
	XeSS::GetSingleton()->ResetPacingHistory();
	logger::info("[ENB scene resize] quality {} -> {} scene={}x{} display={}x{}; engine-window-resize=false real-swapchain-resize=false native-UI-preserved=true",
		oldQuality, a_quality, domain.Width(), domain.Height(), swapChainDesc.Width, swapChainDesc.Height);
	return S_OK;
}

HRESULT DX12SwapChain::ResizeBuffersInternal(bool a_useResizeBuffers1, UINT a_width, UINT a_height, DXGI_FORMAT a_format, UINT a_flags, const UINT*)
{
	presentPacing.Reset();
	// ENB's outer wrapper still needs its ResizeBuffers notification, but a
	// quality-only transaction must never reach the real display swapchain.
	if (sceneResizeActive) {
		if (!sceneResizeObserved) {
			if (!pendingSceneProxy) { return E_UNEXPECTED; }
			pendingSceneProxy.swap(swapChainBufferProxyENB);
			// Commit the virtual descriptor with the buffer, not before the
			// outer ENB wrapper enters ResizeBuffers and inspects its old state.
			ENBRenderDomain::Get().SetQuality(pendingSceneQuality, swapChainDesc.Width, swapChainDesc.Height);
			sceneResizeObserved = true;
		}
		return S_OK;
	}
	const auto operation = a_useResizeBuffers1 ? "ResizeBuffers1" : "ResizeBuffers";
	if (!swapChain || deviceLost) {
		return DXGI_ERROR_DEVICE_REMOVED;
	}

	SuspendTemporalFeatures(operation);
	// Resize releases both D3D12 resources and D3D11/ENB shared resources.
	// Drain the interop direction first so the D3D11 immediate context cannot
	// still reference a resource that is destroyed below.
	if (deviceLost || !WaitForInteropIdle()) {
		return DXGI_ERROR_DEVICE_REMOVED;
	}
	Streamline::GetSingleton()->DestroyDLSSResources();
	ReleaseResizeDependentResources();

	const auto format = a_format == DXGI_FORMAT_UNKNOWN ? swapChainDesc.Format : a_format;
	if (ENBRenderDomain::Get().Active()) {
		// Game / ENB resize arguments describe the virtual buffer. The real
		// swapchain follows the HWND, never the low-resolution descriptor.
		RECT client{};
		if (GetClientRect(hwnd, &client) && client.right > client.left && client.bottom > client.top) {
			a_width = static_cast<UINT>(client.right - client.left);
			a_height = static_cast<UINT>(client.bottom - client.top);
		} else {
			a_width = swapChainDesc.Width;
			a_height = swapChainDesc.Height;
		}
	}
	// DXGI does not allow changing the waitable flag through ResizeBuffers.
	// In particular, ignore a flag echoed from SL's internal swapchain by ENB.
	auto resizeFlags = (a_flags | swapChainDesc.Flags) & ~DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
	if (applicationFrameLatencyWaitable) {
		resizeFlags |= DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
	}
	// The D3D11-facing proxy never transfers ownership of this private output
	// domain to a caller queue/node. Preserve the queue chosen at creation:
	// DLSS-G may present on its own pacer queue, not our game commandQueue.
	// Passing the game queue to ResizeBuffers1 reassigns its real backbuffers
	// and makes subsequent FG pacer submissions fail with ACCESS_DENIED.
	const auto result = swapChain->ResizeBuffers(kDX12FrameCount, a_width, a_height, format, resizeFlags);

	if (FAILED(result)) {
		logger::error("[DX12SwapChain] {} failed result=0x{:08X} width={} height={} format={} flags=0x{:X}", operation, static_cast<uint32_t>(result), a_width, a_height, static_cast<uint32_t>(format), resizeFlags);
		RestoreResizeDependentResources(operation);
		return result;
	}

	ConfigureFrameLatency();
	RestoreResizeDependentResources(operation);
	if (!swapChainBufferProxy && !swapChainBufferProxyENB) {
		return DXGI_ERROR_DEVICE_RESET;
	}
	Streamline::GetSingleton()->RequestTemporalReset();
	windowStateDirty.store(true, std::memory_order_release);
	logger::info("[DX12SwapChain] {} completed {}x{} format={} buffers={}", operation, swapChainDesc.Width, swapChainDesc.Height, static_cast<uint32_t>(swapChainDesc.Format), swapChainDesc.BufferCount);
	return S_OK;
}

HRESULT DX12SwapChain::ResizeBuffers(UINT, UINT a_width, UINT a_height, DXGI_FORMAT a_format, UINT a_flags)
{
	return ResizeBuffersInternal(false, a_width, a_height, a_format, a_flags, nullptr);
}

HRESULT DX12SwapChain::ResizeBuffers1(UINT, UINT a_width, UINT a_height, DXGI_FORMAT a_format, UINT a_flags, const UINT* a_creationNodeMask, IUnknown* const*)
{
	return ResizeBuffersInternal(true, a_width, a_height, a_format, a_flags, a_creationNodeMask);
}

HRESULT DX12SwapChain::SetFullscreenState(BOOL a_fullscreen, IDXGIOutput* a_target)
{
	presentPacing.Reset();
	if (!swapChain || deviceLost) {
		return DXGI_ERROR_DEVICE_REMOVED;
	}
	SuspendTemporalFeatures("SetFullscreenState");
	if (deviceLost) {
		return DXGI_ERROR_DEVICE_REMOVED;
	}
	const auto result = swapChain->SetFullscreenState(a_fullscreen, a_target);
	windowStateDirty.store(true, std::memory_order_release);
	return result;
}

HRESULT DX12SwapChain::ResizeTarget(const DXGI_MODE_DESC* a_newTargetParameters)
{
	if (!a_newTargetParameters) {
		return E_INVALIDARG;
	}
	if (!swapChain || deviceLost) {
		return DXGI_ERROR_DEVICE_REMOVED;
	}
	SuspendTemporalFeatures("ResizeTarget");
	if (deviceLost) {
		return DXGI_ERROR_DEVICE_REMOVED;
	}
	auto targetMode = *a_newTargetParameters;
	if (ENBRenderDomain::Get().Active()) {
		// The virtual mode must not resize the HWND / output to scene resolution.
		targetMode.Width = swapChainDesc.Width;
		targetMode.Height = swapChainDesc.Height;
	}
	const auto result = swapChain->ResizeTarget(&targetMode);
	windowStateDirty.store(true, std::memory_order_release);
	return result;
}

void DX12SwapChain::CreateInterop()
{
	ENBRenderDomain::Get().Initialize(swapChainDesc.Width, swapChainDesc.Height);
	if (GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "wine_get_version")) {
		DX::ThrowIfFailed(d3d11Device->CreateFence(0, D3D11_FENCE_FLAG_NONE, IID_PPV_ARGS(d3d11Fence.put())));
		DX::ThrowIfFailed(d3d12Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(d3d12Fence.put())));
		DX::ThrowIfFailed(d3d12Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(commandFence.put())));
		protonFence = std::make_unique<ProtonFence>();
		protonFence->Initialize(d3d11Fence.get(), d3d12Fence.get());
		logger::info("[Interop] Wine: private fences, asynchronous D3D11 -> D3D12");
		RecreateInteropTextures();
		return;
	}
	DX::ThrowIfFailed(d3d12Device->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(d3d12Fence.put())));
	DX::ThrowIfFailed(d3d12Device->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(commandFence.put())));
	const auto openSharedFence = [&](ID3D12Fence* fence, winrt::com_ptr<ID3D11Fence>& target) {
		winrt::handle sharedHandle;
		DX::ThrowIfFailed(d3d12Device->CreateSharedHandle(fence, nullptr, GENERIC_ALL, nullptr, sharedHandle.put()));
		DX::ThrowIfFailed(d3d11Device->OpenSharedFence(sharedHandle.get(), IID_PPV_ARGS(target.put())));
	};
	openSharedFence(d3d12Fence.get(), d3d11Fence);
	openSharedFence(commandFence.get(), d3d11CommandFence);
	RecreateInteropTextures();
}

void DX12SwapChain::RecreateInteropTextures()
{
	interopReady = false;
	D3D11_TEXTURE2D_DESC textureDesc{};
	textureDesc.Width = swapChainDesc.Width;
	textureDesc.Height = swapChainDesc.Height;
	textureDesc.MipLevels = 1;
	textureDesc.ArraySize = 1;
	textureDesc.Format = swapChainDesc.Format;
	textureDesc.SampleDesc.Count = 1;
	textureDesc.Usage = D3D11_USAGE_DEFAULT;
	textureDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET | D3D11_BIND_UNORDERED_ACCESS;
	const auto& domain = ENBRenderDomain::Get();
	if (domain.Active()) {
		textureDesc.Width = domain.Width();
		textureDesc.Height = domain.Height();
	}

	if (enbLoaded) {
		swapChainBufferProxyENB = std::make_unique<D3D11D3D12SharedTexture>(textureDesc, d3d11Device.get(), d3d12Device.get());
		swapChainBufferProxy = nullptr;
	} else {
		winrt::com_ptr<ID3D11Texture2D> proxyTexture;
		DX::ThrowIfFailed(d3d11Device->CreateTexture2D(&textureDesc, nullptr, proxyTexture.put()));
		swapChainBufferProxy = std::make_unique<Texture2D>(proxyTexture.detach());
		swapChainBufferProxyENB = nullptr;
	}
	for (auto& context : commandContexts) {
		context.retainedPresentOverride = nullptr;
		context.screenshotInput.reset();
		context.screenshotOutput.reset();
	}
	textureDesc.Width = swapChainDesc.Width;
	textureDesc.Height = swapChainDesc.Height;
	textureDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
	for (auto& staging : presentStaging) {
		staging = std::make_unique<D3D11D3D12SharedTexture>(textureDesc, d3d11Device.get(), d3d12Device.get());
	}
	menuComposite.reset();
	menuComposite11.reset();
	menuOverlayView = nullptr;
	menuOverlayUAV = nullptr;
	menuCompositeShader = nullptr;
	menuComputeState = nullptr;
	menuOverlayTexture = nullptr;
	menuStaging.reset();
	menuStagingFenceValue = 0;
	interopReady = true;
}

DX12SwapChain::CommandContext& DX12SwapChain::AcquireCommandContext()
{
	if (deviceLost) {
		DX::ThrowIfFailed(DXGI_ERROR_DEVICE_REMOVED);
	}
	FrameTiming::SampleQueueClock(commandQueue.get(), gpuTimestampFrequency, lastProfileCalibrationFrame);
	const auto completedValue = commandFence ? commandFence->GetCompletedValue() : 0;
	if (completedValue == std::numeric_limits<UINT64>::max()) {
		deviceLost = true;
		DX::ThrowIfFailed(DXGI_ERROR_DEVICE_REMOVED);
	}
	for (UINT i = 0; i < std::size(commandContexts); ++i) {
		const auto contextIndex = (nextCommandContext + i) % std::size(commandContexts);
		auto& context = commandContexts[contextIndex];
		if (context.fenceValue == 0 || completedValue >= context.fenceValue) {
			ConsumeLatencyTimestamp(context);
			context.timing.Collect(gpuTimestampFrequency);
			nextCommandContext = static_cast<UINT>((contextIndex + 1) % std::size(commandContexts));
			context.index = static_cast<UINT>(contextIndex);
			context.fenceValue = 0;
			context.retainedPresentOverride = nullptr;
			context.screenshotInput.reset();
			context.screenshotOutput.reset();
			context.osd.resources.reset();
			DX::ThrowIfFailed(context.allocator->Reset());
			DX::ThrowIfFailed(context.list->Reset(context.allocator.get(), nullptr));
			return context;
		}
	}

	UINT waitContextIndex = nextCommandContext;
	auto waitValue = std::numeric_limits<UINT64>::max();
	for (UINT i = 0; i < std::size(commandContexts); ++i) {
		if (const auto value = commandContexts[i].fenceValue; value != 0 && value < waitValue) {
			waitContextIndex = i;
			waitValue = value;
		}
	}

	if (!WaitForCommandFence(waitValue)) {
		DX::ThrowIfFailed(DXGI_ERROR_DEVICE_REMOVED);
	}
	nextCommandContext = static_cast<UINT>((waitContextIndex + 1) % std::size(commandContexts));
	auto& context = commandContexts[waitContextIndex];
	ConsumeLatencyTimestamp(context);
	context.timing.Collect(gpuTimestampFrequency);
	context.index = waitContextIndex;
	context.fenceValue = 0;
	context.retainedPresentOverride = nullptr;
	context.screenshotInput.reset();
	context.screenshotOutput.reset();
	context.osd.resources.reset();
	DX::ThrowIfFailed(context.allocator->Reset());
	DX::ThrowIfFailed(context.list->Reset(context.allocator.get(), nullptr));
	return context;
}

void DX12SwapChain::NoteSimulationStart(uint32_t frame)
{
	if (!IsAppGPULatencySampleFrame(frame)) return;
	LARGE_INTEGER now{};
	if (!qpcFrequency || !QueryPerformanceCounter(&now)) return;
	const auto generation = latencyGeneration.load(std::memory_order_acquire);
	std::scoped_lock lock(simulationStartMutex);
	auto& start = simulationStarts[frame % simulationStarts.size()];
	if (start.frame == frame && start.generation == generation) return;
	start = { frame, static_cast<uint64_t>(now.QuadPart), generation };
}

void DX12SwapChain::ResetLatencyTelemetry()
{
	Streamline::GetSingleton()->ResetReflexLatencyHistory();
	latencyGeneration.fetch_add(1, std::memory_order_acq_rel);
	std::scoped_lock lock(latencySampleMutex);
	latestAppGPULatencyMs = 0.0f;
	latestAppGPULatencySampleQPC = 0;
}

void DX12SwapChain::RecordLatencyTimestamp(CommandContext& context, uint32_t frame)
{
	context.latencyPending = false;
	if (!latencyQueryHeap || !context.latencyReadback || !gpuTimestampFrequency ||
		!Streamline::GetSingleton()->HasRenderMarkerForFrame(frame)) return;
	SimulationStart start{};
	{
		std::scoped_lock lock(simulationStartMutex);
		start = simulationStarts[frame % simulationStarts.size()];
	}
	const auto generation = latencyGeneration.load(std::memory_order_acquire);
	if (start.frame != frame || start.generation != generation || !start.qpc) return;
	uint64_t gpuClock = 0, cpuClock = 0;
	if (FAILED(commandQueue->GetClockCalibration(&gpuClock, &cpuClock))) return;
	context.latencyFrame = frame;
	context.latencyGeneration = generation;
	context.latencySimulationQPC = start.qpc;
	context.latencyCalibrationGPU = gpuClock;
	context.latencyCalibrationCPU = cpuClock;
	context.latencyPresentSucceeded = false;
	context.list->EndQuery(latencyQueryHeap.get(), D3D12_QUERY_TYPE_TIMESTAMP, context.index);
	context.list->ResolveQueryData(latencyQueryHeap.get(), D3D12_QUERY_TYPE_TIMESTAMP,
		context.index, 1, context.latencyReadback.get(), 0);
	context.latencyPending = true;
}

void DX12SwapChain::ConsumeLatencyTimestamp(CommandContext& context)
{
	if (!context.latencyPending || !commandFence || context.fenceValue == UINT64_MAX || deviceLost) return;
	const auto completed = commandFence->GetCompletedValue();
	if (completed == UINT64_MAX || completed < context.fenceValue) return;
	context.latencyPending = false;
	if (!context.latencyPresentSucceeded ||
		context.latencyGeneration != latencyGeneration.load(std::memory_order_acquire)) return;
	const D3D12_RANGE readRange{ 0, sizeof(uint64_t) };
	void* data = nullptr;
	if (FAILED(context.latencyReadback->Map(0, &readRange, &data)) || !data) return;
	const auto gpuEnd = *static_cast<const uint64_t*>(data);
	const D3D12_RANGE writeRange{ 0, 0 };
	context.latencyReadback->Unmap(0, &writeRange);
	if (gpuEnd < context.latencyCalibrationGPU) return;
	const auto cpuEnd = static_cast<long double>(context.latencyCalibrationCPU) +
		static_cast<long double>(gpuEnd - context.latencyCalibrationGPU) *
		static_cast<long double>(qpcFrequency) / static_cast<long double>(gpuTimestampFrequency);
	const auto spanMs = (cpuEnd - static_cast<long double>(context.latencySimulationQPC)) *
		1000.0L / static_cast<long double>(qpcFrequency);
	if (spanMs <= 0.0L || spanMs > 1000.0L) return;
	LARGE_INTEGER now{};
	if (!QueryPerformanceCounter(&now)) return;
	const auto sampleQPC = static_cast<uint64_t>(cpuEnd);
	if (cpuEnd < 0.0L ||
		sampleQPC > static_cast<uint64_t>(now.QuadPart) + qpcFrequency / 10 ||
		static_cast<uint64_t>(now.QuadPart) > sampleQPC + 2 * qpcFrequency) return;
	std::scoped_lock lock(latencySampleMutex);
	if (context.latencyGeneration != latencyGeneration.load(std::memory_order_acquire)) return;
	if (latestAppGPULatencyGeneration == context.latencyGeneration &&
		sampleQPC <= latestAppGPULatencySampleQPC) return;
	latestAppGPULatencyMs = static_cast<float>(spanMs);
	latestAppGPULatencyGeneration = context.latencyGeneration;
	latestAppGPULatencySampleQPC = sampleQPC;
}

bool DX12SwapChain::GetSimulationToAppGPUCompletionMs(float& a_ms)
{
	if (!commandFence || !qpcFrequency) return false;
	for (auto& context : commandContexts) ConsumeLatencyTimestamp(context);
	LARGE_INTEGER now{};
	std::scoped_lock lock(latencySampleMutex);
	if (!QueryPerformanceCounter(&now) || !latestAppGPULatencySampleQPC ||
		latestAppGPULatencyGeneration != latencyGeneration.load(std::memory_order_acquire) ||
		static_cast<uint64_t>(now.QuadPart) < latestAppGPULatencySampleQPC ||
		static_cast<uint64_t>(now.QuadPart) - latestAppGPULatencySampleQPC > 2 * qpcFrequency) return false;
	a_ms = latestAppGPULatencyMs;
	return true;
}

void DX12SwapChain::ExecuteCommandContext(CommandContext& a_context, bool a_fenceAfterPresent)
{
	FrameTiming::CpuScope timing("Interop.D3D12Submit");
	DX::ThrowIfFailed(a_context.list->Close());
	// Once submitted, this allocator and its retained resources must never look
	// idle again unless a successfully signalled fence proves completion.
	a_context.fenceValue = UINT64_MAX;
	ID3D12CommandList* lists[] = { a_context.list.get() };
	commandQueue->ExecuteCommandLists(static_cast<UINT>(std::size(lists)), lists);
	XeSS::GetSingleton()->OnCommandsSubmitted(a_context.list.get());

#ifndef UPSCALING_NR_CAPTURE
	// The post-Present fence covers both this list and work enqueued by
	// the presentation wrapper. Retire this allocator on that one signal.
	if (a_fenceAfterPresent) return;
#endif
	FrameTiming::CpuScope signal("Interop.D3D12SubmissionSignal");
	const auto signalValue = commandFenceValue++;
	const auto signalResult = commandQueue->Signal(commandFence.get(), signalValue);
	if (FAILED(signalResult)) {
		deviceLost = true;
		DX::ThrowIfFailed(signalResult);
	}
	a_context.fenceValue = signalValue;
#ifdef UPSCALING_NR_CAPTURE
	NRDiagnosticCapture::Submitted(a_context.list.get(), commandFence.get(), signalValue);
#endif
}

void DX12SwapChain::ConfigureFrameLatency()
{
	std::scoped_lock lock(frameLatencyMutex);
	frameLatencyEvent.close();
	frameLatencyFrameValid = false;
	frameLatencyRetryAfter = 0;
	if (!swapChain) { return; }
	if (!applicationFrameLatencyWaitable) {
		// No app flag at creation: never consume or reconfigure SL's waitable.
		// This stays true across FG toggles and ordinary resource resizes.
		logger::info("[Presentation] No application DXGI waitable requested; presenter owns queue pacing; retaining pre-input FPS limiter and fence pacing");
		return;
	}
	// Optional throughput policy for a native, application-owned swapchain.
	// One extra queued frame permits CPU/GPU overlap. Do not change FSR's
	// outer-SDK policy; the Streamline-owned path already returned above.
	const UINT frameLatency = FidelityFX::GetSingleton()->IsFrameGenerationSwapChainActive() ? 1u : 2u;
	const auto result = swapChain->SetMaximumFrameLatency(frameLatency);
	if (FAILED(result)) {
		logger::warn("[Presentation] SetMaximumFrameLatency({}) failed hr=0x{:08X}; retaining fence pacing", frameLatency, static_cast<uint32_t>(result));
		return;
	}
	// DXGI and the FidelityFX replacement each return a caller-owned handle.
	frameLatencyEvent.attach(swapChain->GetFrameLatencyWaitableObject());
	if (!frameLatencyEvent) {
		logger::warn("[Presentation] Frame-latency event unavailable; retaining fence pacing");
		return;
	}
	logger::info("[Presentation] DXGI frame latency={}; wait before input via outer swapchain", frameLatency);
}

void DX12SwapChain::WaitForPresentationCapacity(uint32_t frame)
{
	FrameTiming::CpuScope timing("Pacing.DXGICapacity", frame);
	std::scoped_lock lock(frameLatencyMutex);
	if (!frameLatencyEvent || (frameLatencyFrameValid && frameLatencyFrame == frame)) { return; }
	frameLatencyFrame = frame;
	frameLatencyFrameValid = true;
	// A loading gap is not a broken handle. Poll during cooldown so a transient
	// timeout neither permanently removes pacing nor costs 100 ms every frame.
	if (GetTickCount64() < frameLatencyRetryAfter) {
		if (WaitForSingleObjectEx(frameLatencyEvent.get(), 0, FALSE) == WAIT_OBJECT_0) {
			frameLatencyRetryAfter = 0;
		}
		return;
	}
	// Bound the wait for minimized/occluded windows and broken SDK events.
	// Do not pump messages here: that could reenter renderer/resize hooks.
	DWORD result = WAIT_TIMEOUT;
	for (unsigned attempt = 0; attempt < 10; ++attempt) {
		if (IsWindowUnavailable()) { return; }
		result = WaitForSingleObjectEx(frameLatencyEvent.get(), 10, FALSE);
		if (result != WAIT_TIMEOUT) { break; }
	}
	if (result == WAIT_TIMEOUT) {
		frameLatencyRetryAfter = GetTickCount64() + 1000;
	} else if (result != WAIT_OBJECT_0) {
		logger::warn("[Presentation] Frame-latency wait result={}; disabled until swapchain reconfiguration", result);
		frameLatencyEvent.close();
	}
}

void DX12SwapChain::NotifyLoadingScreen(bool active, LoadingSource source)
{
	// F4SE save loads and LoadingMenu can overlap and finish in either order.
	const auto bit = static_cast<uint64_t>(source);
	auto previous = loadingState.load(std::memory_order_relaxed);
	while (((previous & bit) != 0) != active) {
		const auto sources = previous & kLoadingSources;
		const auto updated = active ? sources | bit : sources & ~bit;
		auto epoch = previous & ~kLoadingSources;
		if ((sources == 0) != (updated == 0)) epoch += kLoadingSources + 1;
		const auto next = epoch | updated;
		if (loadingState.compare_exchange_weak(previous, next, std::memory_order_release, std::memory_order_relaxed)) break;
	}
}

void DX12SwapChain::BeginLoadingFrame()
{
	const auto state = loadingState.load(std::memory_order_acquire);
	const auto epoch = state & ~kLoadingSources;
	if (epoch == appliedLoadingEpoch.load(std::memory_order_relaxed)) return;
	// Renderer::Begin owns the transition, including open+close with no draws.
	loadingResumeFrames.store(2, std::memory_order_release);
	presentPacing.Reset();
	ResetLatencyTelemetry();
	{
		std::scoped_lock lock(frameLatencyMutex);
		frameLatencyFrameValid = false;
		frameLatencyRetryAfter = 0;
	}
	Streamline::GetSingleton()->RequestTemporalReset();
	XeSS::GetSingleton()->ResetPacingHistory();
	appliedLoadingEpoch.store(epoch, std::memory_order_release);
	logger::info("[Presentation] Loading {}; latency pacing waits for two gameplay Presents (frame={} epoch={})",
		(state & kLoadingSources) ? "started" : "ended", Util::State_GetSingleton()->frameCount, epoch);
}

void DX12SwapChain::PaceFrameStart(uint32_t frame)
{
	FrameTiming::CpuScope timing("Pacing.BeforeInput", frame);
	if (IsLoadingRecoveryPending()) {
		presentPacing.Reset();
		return;
	}
	if (!IsReady() || deviceLost || IsWindowUnavailable()) {
		presentPacing.Reset();
		return;
	}
	const auto* streamline = Streamline::GetSingleton();
	const auto multiplier = streamline->dlssgActive ? streamline->GetDLSSGPacingMultiplier() :
		(XeSS::GetSingleton()->FGEnabled() ? XeSS::GetSingleton()->PacingMultiplier() : (FidelityFX::GetSingleton()->IsFrameGenerationEnabled() ? 2u : 1u));
	// Main::OnIdle is the pre-input entry; Renderer::Begin handles standalone
	// loading/movie draws. The same frame reaching both must only wait once.
	// UpdateDLSSG already passes the user's output target to Dynamic MFG.
	// Dividing it by the hardware maximum unnecessarily throttles real frames.
	// A dynamic SDK target is not a strict host-side output FPS ceiling.
	const auto hostOutputLimit = streamline->UsesDynamicDLSSGPacing() ? 0u :
		Upscaling::GetSingleton()->settings.outputFPSLimit;
	presentPacing.WaitForFrame(frame, hostOutputLimit, multiplier, hwnd);
	WaitForPresentationCapacity(frame);
}

void DX12SwapChain::WaitForFrameStart()
{
	if (!CanUseD3D12FrameGeneration() || IsWindowUnavailable()) {
		return;
	}
	const auto* upscaling = Upscaling::GetSingleton();
	// XeFG owns the swapchain even while interpolation is off; only active FG
	// needs to bypass the bounded pre-input Present throttle.
	if (upscaling->IsFrameGenerationActive() || upscaling->IsExternalFrameGenerationActive() ||
		XeSS::GetSingleton()->FGEnabled() ||
		FidelityFX::GetSingleton()->IsFrameGenerationEnabled() || Streamline::GetSingleton()->NeedsDLSSGPresentSafety()) {
		return;
	}

	// Keep at most one previous native Present outstanding before sampling input.
	// Wait for the second-newest post-Present fence, leaving the newest frame
	// available to overlap CPU simulation with GPU work. Buffer indices need
	// not be in chronological order. Zero values also cover initial warm-up.
	UINT64 newest = 0;
	UINT64 secondNewest = 0;
	for (const auto& slot : presentSlotFenceValues) {
		const auto value = slot.load(std::memory_order_acquire);
		if (value > newest) {
			secondNewest = newest;
			newest = value;
		} else if (value > secondNewest) {
			secondNewest = value;
		}
	}
	// Main::OnIdle can run separately from D3D11 recording. This pre-input
	// throttle only waits for an already published Present, never flushes D3D11.
	WaitForCommandFence(secondNewest, false);
	// Present retains its slot-reuse check for standalone loading draws,
	// FG transitions and wait failures. No resource retirement rules change.
}

bool DX12SwapChain::FenceFrameSlotAfterPresent(UINT a_frameIndex, CommandContext* a_context)
{
	FrameTiming::CpuScope timing("Interop.PostPresentSignal");
	if (a_frameIndex >= std::size(frameSlotFenceValues) || !commandQueue || !commandFence) {
		return false;
	}
	const auto signalValue = commandFenceValue++;
	const auto result = commandQueue->Signal(commandFence.get(), signalValue);
	if (FAILED(result)) {
		deviceLost = true;
		logger::error("[DX12SwapChain] Post-Present signal failed result=0x{:08X}", static_cast<uint32_t>(result));
		return false;
	}
	frameSlotFenceValues[a_frameIndex] = signalValue;
	presentSlotFenceValues[a_frameIndex].store(signalValue, std::memory_order_release);
	const auto* upscaling = Upscaling::GetSingleton();
	if (inputsUsedAtPresent[a_frameIndex] || upscaling->IsFrameGenerationActive() ||
		upscaling->IsExternalFrameGenerationActive() || Streamline::GetSingleton()->NeedsDLSSGPresentSafety()) {
		inputReuseFenceValues[a_frameIndex] = signalValue;
	}
	if (a_context) {
		a_context->fenceValue = signalValue;
	}
	inputsUsedAtPresent[a_frameIndex] = false;
	return true;
}

bool DX12SwapChain::WaitForCommandFence(UINT64 a_value, bool a_publishD3D11)
{
	if (deviceLost || a_value == UINT64_MAX) {
		return false;
	}
	if (!commandFence || a_value == 0) {
		return true;
	}
	const auto completedValue = commandFence->GetCompletedValue();
	if (completedValue == std::numeric_limits<UINT64>::max()) {
		deviceLost = true;
		logger::error("[DX12SwapChain] Command fence reports device removal while waiting for {}", a_value);
		return false;
	}
	if (completedValue >= a_value) {
		return true;
	}
	const auto frame = a_publishD3D11 ? UINT32_MAX : FrameTiming::CurrentFrame() + 1;
	FrameTiming::CpuScope timing(a_publishD3D11 ? "Fence.RenderThread.Wait" : "Fence.BeforeInput.Wait", frame, true);
	// There is no native D3D11 Present to submit pending producer signals.
	// Publish them before blocking the CPU on a D3D12 consumer fence (including
	// menu/allocator reuse waits). Flush does not wait for GPU completion.
	if (a_publishD3D11 && d3d11Context) d3d11Context->Flush();
	// The input and render threads can wait for different values at the same
	// time. A shared auto-reset event can wake the other waiter and lose the
	// completion that this thread was waiting for.
	static thread_local winrt::handle commandFenceEvent;
	if (!commandFenceEvent) {
		commandFenceEvent.attach(CreateEventW(nullptr, FALSE, FALSE, nullptr));
		if (!commandFenceEvent) {
			DX::ThrowIfFailed(HRESULT_FROM_WIN32(GetLastError()));
		}
	}

	const auto eventResult = commandFence->SetEventOnCompletion(a_value, commandFenceEvent.get());
	if (FAILED(eventResult)) {
		deviceLost = true;
		logger::error("[DX12SwapChain] SetEventOnCompletion failed result=0x{:08X} value={}", static_cast<uint32_t>(eventResult), a_value);
		return false;
	}
	// A timed-out earlier registration can signal the reused event, and device
	// removal also wakes fence events. Neither proves this wait's completion.
	const auto deadline = GetTickCount64() + 5000;
	for (;;) {
		const auto now = GetTickCount64();
		const auto remaining = now < deadline ? static_cast<DWORD>(deadline - now) : 0u;
		const auto waitResult = WaitForSingleObjectEx(commandFenceEvent.get(), remaining, FALSE);
		const auto completedAfterWait = commandFence->GetCompletedValue();
		if (completedAfterWait == UINT64_MAX) {
			deviceLost = true;
			return false;
		}
		if (completedAfterWait >= a_value) {
			return true;
		}
		if (waitResult != WAIT_OBJECT_0 || GetTickCount64() >= deadline) {
			const auto removedReason = d3d12Device ? d3d12Device->GetDeviceRemovedReason() : E_FAIL;
			if (FAILED(removedReason)) deviceLost = true;
			logger::error(
				"[DX12SwapChain] Command fence wait failed waitResult=0x{:08X} value={} completed={} removed=0x{:08X}",
				waitResult, a_value, completedAfterWait, static_cast<uint32_t>(removedReason));
			return false;
		}
		// Consume a stale wakeup, then keep waiting for this request within the
		// original timeout. Do not register another event or restart the budget.
	}
}

bool DX12SwapChain::IsFrameSlotComplete(UINT slot) const
{
	if (slot >= frameSlotFenceValues.size() || !commandFence || deviceLost) return false;
	const auto completed = commandFence->GetCompletedValue();
	return completed != UINT64_MAX && completed >= frameSlotFenceValues[slot];
}

HRESULT DX12SwapChain::SignalD3D11(UINT64 value)
{
	const auto hr = d3d11Context->Signal(d3d11Fence.get(), value);
	return SUCCEEDED(hr) && protonFence ? protonFence->Publish(value) : hr;
}

HRESULT DX12SwapChain::WaitOnD3D11(UINT64 value)
{
	// Never put a DXVK GPU wait in front of a Present that may serialize
	// both Vulkan devices. Only actual D3D11 consumers need this CPU wait.
	if (protonFence) return WaitForCommandFence(value) ? S_OK : DXGI_ERROR_DEVICE_REMOVED;
	return d3d11Context->Wait(d3d11CommandFence.get(), value);
}

bool DX12SwapChain::QueueD3D11ReuseWait(UINT64 a_value, const char* gpuMarker)
{
	if (deviceLost) return false;
	if (a_value == 0) return true;
	if (!commandFence || (!d3d11CommandFence && !protonFence) || !d3d11Context) return false;
	const auto completed = commandFence->GetCompletedValue();
	if (completed == UINT64_MAX) {
		deviceLost = true;
		return false;
	}
	if (completed >= a_value) return true;
	FrameTiming::CpuScope timing("Interop.D3D11ReuseWait");
	FrameTiming::Gpu11Scope gpu(gpuMarker);
	return SUCCEEDED(WaitOnD3D11(a_value));
}

bool DX12SwapChain::WaitForFrameSlot(UINT a_frameIndex, bool a_inputsOnly)
{
	if (deviceLost || a_frameIndex >= std::size(frameSlotFenceValues)) {
		return false;
	}

	const auto waitValue = a_inputsOnly ? inputReuseFenceValues[a_frameIndex] : frameSlotFenceValues[a_frameIndex];
	if (waitValue == 0 || waitValue <= queuedReuseFenceValues[a_frameIndex]) {
		return true;
	}

	// Only GPU writes reuse these allocations. Let the CPU keep recording;
	// Present separately bounds frame lead using the unchanged swapchain slots.
	if (!QueueD3D11ReuseWait(waitValue, "Interop.FrameSlotWait")) return false;
	queuedReuseFenceValues[a_frameIndex] = waitValue;
	return true;
}

bool DX12SwapChain::GetRetirementFences(uint64_t& a_d3d11, uint64_t& a_d3d12)
{
	FrameTiming::CpuScope timing("Interop.D3D11RetirementSignal");
	if (!d3d11Context || !d3d11Fence || !commandFence || deviceLost) { return false; }
	const auto value = fenceValue++;
	if (FAILED(SignalD3D11(value))) { return false; }
	a_d3d11 = value;
	a_d3d12 = commandFenceValue - 1;
	return true;
}

bool DX12SwapChain::AreRetirementFencesComplete(uint64_t a_d3d11, uint64_t a_d3d12) const
{
	if (!d3d11Fence || !commandFence || deviceLost) { return false; }
	const auto completed11 = d3d11Fence->GetCompletedValue();
	const auto completed12 = commandFence->GetCompletedValue();
	return completed11 != UINT64_MAX && completed12 != UINT64_MAX &&
		completed11 >= a_d3d11 && completed12 >= a_d3d12;
}

bool DX12SwapChain::WaitForGPUIdle()
{
	if (!commandQueue || !commandFence || deviceLost) {
		return false;
	}

	const auto signalValue = commandFenceValue++;
	const auto signalResult = commandQueue->Signal(commandFence.get(), signalValue);
	if (FAILED(signalResult)) {
		deviceLost = true;
		logger::error("[DX12SwapChain] GPU-idle signal failed result=0x{:08X}", static_cast<uint32_t>(signalResult));
		return false;
	}
	if (!WaitForCommandFence(signalValue)) {
		return false;
	}
	frameSlotFenceValues.fill(0);
	inputReuseFenceValues.fill(0);
	queuedReuseFenceValues.fill(0);
	for (auto& value : presentSlotFenceValues) value.store(0, std::memory_order_relaxed);
	inputsUsedAtPresent.fill(false);
	return true;
}

void DX12SwapChain::SetD3D11Device(ID3D11Device* a_d3d11Device)
{
	DX::ThrowIfFailed(a_d3d11Device->QueryInterface(IID_PPV_ARGS(d3d11Device.put())));
}

void DX12SwapChain::SetD3D11DeviceContext(ID3D11DeviceContext* a_d3d11Context)
{
	DX::ThrowIfFailed(a_d3d11Context->QueryInterface(IID_PPV_ARGS(d3d11Context.put())));
}

HRESULT DX12SwapChain::GetBuffer(UINT, REFIID a_riid, void** a_surface)
{
	if (!a_surface) {
		return E_POINTER;
	}
	if (nativeUIActive && nativeUITexture) {
		return nativeUITexture->resource->QueryInterface(a_riid, a_surface);
	}

	if (swapChainBufferProxyENB) {
		return swapChainBufferProxyENB->resource11->QueryInterface(a_riid, a_surface);
	}

	if (!swapChainBufferProxy) {
		return E_POINTER;
	}

	return swapChainBufferProxy->resource->QueryInterface(a_riid, a_surface);
}

bool DX12SwapChain::WaitForInteropIdle()
{
	if (!commandQueue || !commandFence || deviceLost) {
		return false;
	}
	// Before interop initialization there cannot be any D3D11 shared resource
	// owned by this wrapper. Preserve the D3D12-only startup/teardown path.
	if (!d3d11Context || !d3d11Fence || !d3d12Fence) {
		return WaitForGPUIdle();
	}
	const auto value = fenceValue++;
	if (FAILED(SignalD3D11(value))) {
		return false;
	}
	d3d11Context->Flush();
	return SUCCEEDED(commandQueue->Wait(d3d12Fence.get(), value)) && WaitForGPUIdle();
}

void DX12SwapChain::EndNativeUI()
{
	// Renderer::Begin resets menu composition for both ENB and non-ENB frames.
	nativeUIIncludesScene = false;
	if (!nativeUIActive) {
		return;
	}
	d3d11Context->OMSetRenderTargets(0, nullptr, nullptr);
	auto* renderer = RE::BSGraphics::GetRendererData();
	renderer->renderTargets[0] = savedSceneTarget;
	if (nativeUIWindowTargetActive) {
		auto& windowTarget = renderer->renderWindow[0].swapChainRenderTarget;
		// RendererWindow owns its view references; RT0 only borrows them.
		if (windowTarget.rtView) { windowTarget.rtView->Release(); }
		if (windowTarget.srView) { windowTarget.srView->Release(); }
		if (windowTarget.uaView) { windowTarget.uaView->Release(); }
		windowTarget = savedSceneWindowTarget;
		nativeUIWindowTargetActive = false;
	}
	nativeUIActive = false;
	ENBRenderDomain::Get().ApplySceneDimensions();
}

void DX12SwapChain::PublishNativeUIForOverlays()
{
	if (UpscalingMenu::IsOpen()) {
		ResolveNativeUIForMenu("UI.ResolveForModMenu");
	}
	if (!nativeUIActive || nativeUIWindowTargetActive) { return; }
	// Only after engine UI/model rendering has finished. RendererWindow is
	// also an engine input; aliasing it during Interface3D can feed UI back
	// into model composition. Late Present overlays still need this alias.
	auto* renderer = RE::BSGraphics::GetRendererData();
	auto& windowTarget = renderer->renderWindow[0].swapChainRenderTarget;
	savedSceneWindowTarget = windowTarget;
	windowTarget = renderer->renderTargets[0];
	windowTarget.rtView->AddRef();
	windowTarget.srView->AddRef();
	windowTarget.uaView->AddRef();
	nativeUIWindowTargetActive = true;
}

std::shared_ptr<D3D11D3D12SharedTexture> DX12SwapChain::CaptureScreenshot()
{
	if (!IsReady() || deviceLost || IsWindowUnavailable() || sceneResizeActive) {
		return {};
	}
	// Match Present's source selection without changing any engine targets or
	// consuming presentOverrideFinalColor. This also covers non-ENB split UI.
	auto* source = nativeUIActive && nativeUITexture ? nativeUITexture->resource.get() :
		swapChainBufferProxyENB ? swapChainBufferProxyENB->resource11.get() :
		swapChainBufferProxy ? swapChainBufferProxy->resource.get() : nullptr;
	if (!source || !swapChainDesc.Width || !swapChainDesc.Height) {
		return {};
	}
	try {
		D3D11_TEXTURE2D_DESC desc{};
		source->GetDesc(&desc);
		if (desc.SampleDesc.Count != 1 || desc.MipLevels != 1 || desc.ArraySize != 1) {
			return {};
		}
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.CPUAccessFlags = 0;
		desc.MiscFlags = 0;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		auto input = std::make_shared<D3D11D3D12SharedTexture>(desc, d3d11Device.get(), d3d12Device.get());
		desc.Width = swapChainDesc.Width;
		desc.Height = swapChainDesc.Height;
		desc.Format = swapChainDesc.Format;
		desc.BindFlags |= D3D11_BIND_RENDER_TARGET;
		auto output = std::make_shared<D3D11D3D12SharedTexture>(desc, d3d11Device.get(), d3d12Device.get());
		auto& command = AcquireCommandContext();
		// Retain both allocations through submission, including error paths.
		command.screenshotInput = input;
		command.screenshotOutput = output;
		command.retainedPresentOverride = nativeUIIncludesScene ? nullptr : presentOverrideFinalColor;
		auto* scene = command.retainedPresentOverride.get();
		auto* ui = input->resource12.get();
		auto* image = output->resource12.get();
		d3d11Context->CopyResource(input->resource11.get(), source);
		const auto inputFence = fenceValue++;
		DX::ThrowIfFailed(SignalD3D11(inputFence));
		d3d11Context->Flush();
		DX::ThrowIfFailed(commandQueue->Wait(d3d12Fence.get(), inputFence));
		std::array<D3D12_RESOURCE_BARRIER, 3> barriers{};
		UINT count = 0;
		barriers[count++] = CD3DX12_RESOURCE_BARRIER::Transition(ui, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
		barriers[count++] = CD3DX12_RESOURCE_BARRIER::Transition(image, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET);
		if (scene) {
			barriers[count++] = CD3DX12_RESOURCE_BARRIER::Transition(scene, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
		}
		command.list->ResourceBarrier(count, barriers.data());
		const bool rendered = D3D12UIComposite::GetSingleton()->Render(d3d12Device.get(), command.list.get(), image,
			scene ? scene : ui, scene ? ui : nullptr, desc.Format, desc.Width, desc.Height,
			command.index, static_cast<uint32_t>(std::size(commandContexts)));
		for (UINT i = 0; i < count; ++i) {
			std::swap(barriers[i].Transition.StateBefore, barriers[i].Transition.StateAfter);
		}
		command.list->ResourceBarrier(count, barriers.data());
		ExecuteCommandContext(command);
		// The game's encoder immediately maps a D3D11 staging copy. Finish the
		// D3D12 write on the CPU before handing the shared texture to its context.
		if (!WaitForCommandFence(command.fenceValue) || !rendered) {
			logger::warn("[Screenshot] Composite unavailable; using the engine capture path");
			return {};
		}
		return output;
	} catch (const std::exception& e) {
		logger::error("[Screenshot] Composite failed; using the engine capture path: {}", e.what());
		return {};
	}
}

bool DX12SwapChain::PrepareNativeUIForEngineComposition(const char* marker)
{
	if (!IsReady() || deviceLost || IsWindowUnavailable() || sceneResizeActive) {
		return false;
	}
	if (nativeUIIncludesScene) {
		return true;
	}
	if (!presentOverrideFinalColor) {
		return false;  // No split D3D12 world/D3D11 UI to resolve.
	}
	try {
		ResolveNativeUIForMenu(marker);
	} catch (const std::exception& e) {
		logger::error("[UI composite] Engine menu composition failed: {}", e.what());
		return false;
	}
	return nativeUIIncludesScene;
}

bool DX12SwapChain::ResolveNativeUIOnD3D11(ID3D11Texture2D* a_uiTarget)
{
	if (!presentOverrideSharedColor) { return false; }
	D3D11_TEXTURE2D_DESC desc{};
	a_uiTarget->GetDesc(&desc);
	if (desc.Format != swapChainDesc.Format || desc.Width != swapChainDesc.Width || desc.Height != swapChainDesc.Height ||
		desc.SampleDesc.Count != 1 || desc.MipLevels != 1 || desc.ArraySize != 1) { return false; }
	if (menuOverlayTexture.get() != a_uiTarget) {
		menuOverlayUAV = nullptr;
		menuOverlayView = nullptr;
		menuCompositeShader = nullptr;
		const bool floatTarget = desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT;
		const bool unormTarget = desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM || desc.Format == DXGI_FORMAT_R10G10B10A2_UNORM;
		D3D11_FEATURE_DATA_FORMAT_SUPPORT2 support{ desc.Format };
		if ((floatTarget || unormTarget) && (desc.BindFlags & D3D11_BIND_UNORDERED_ACCESS) &&
			SUCCEEDED(d3d11Device->CheckFeatureSupport(D3D11_FEATURE_FORMAT_SUPPORT2, &support, sizeof(support))) &&
			(support.OutFormatSupport2 & D3D11_FORMAT_SUPPORT2_UAV_TYPED_LOAD)) {
			d3d11Device->CreateUnorderedAccessView(a_uiTarget, nullptr, menuOverlayUAV.put());
		}
		if (!menuOverlayUAV && FAILED(d3d11Device->CreateShaderResourceView(a_uiTarget, nullptr, menuOverlayView.put()))) {
			menuOverlayTexture = nullptr;
			return false;
		}
		menuOverlayTexture.copy_from(a_uiTarget);
	}
	if (!menuOverlayUAV && !menuComposite11) {
		// Match the D3D12 target's conversion. Formats without typed UAV
		// stores continue through the existing D3D12 compositor.
		UINT formatSupport = 0;
		if (FAILED(d3d11Device->CheckFormatSupport(desc.Format, &formatSupport)) ||
			!(formatSupport & D3D11_FORMAT_SUPPORT_TYPED_UNORDERED_ACCESS_VIEW)) { return false; }
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
		desc.MiscFlags = 0;
		desc.CPUAccessFlags = 0;
		winrt::com_ptr<ID3D11Texture2D> texture;
		if (FAILED(d3d11Device->CreateTexture2D(&desc, nullptr, texture.put()))) { return false; }
		auto output = std::make_unique<Texture2D>(texture.detach());
		if (FAILED(d3d11Device->CreateUnorderedAccessView(output->resource.get(), nullptr, output->uav.put()))) { return false; }
		menuComposite11 = std::move(output);
	}
	if (!menuCompositeShader) {
		constexpr char source[] = R"(
Texture2D<float4> Scene : register(t0);
Texture2D<float4> Overlay : register(t1);
#ifdef UNORM_IN_PLACE
RWTexture2D<unorm float4> Output : register(u0);
#else
RWTexture2D<float4> Output : register(u0);
#endif
SamplerState LinearClamp : register(s0);
[numthreads(8, 8, 1)]
void main(uint3 p : SV_DispatchThreadID)
{
	uint width, height;
	Output.GetDimensions(width, height);
	if (p.x >= width || p.y >= height) return;
	const float4 scene = Scene.SampleLevel(LinearClamp, (float2(p.xy) + 0.5) / float2(width, height), 0);
	#ifdef IN_PLACE
	const float4 ui = Output[p.xy];
#else
	const float4 ui = Overlay.Load(int3(p.xy, 0));
#endif
	Output[p.xy] = float4(ui.rgb + scene.rgb * (1.0 - saturate(ui.a)), 1.0);
})";
		winrt::com_ptr<ID3DBlob> shader;
		const D3D_SHADER_MACRO macros[]{
			{ "IN_PLACE", "1" },
			{ desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT ? nullptr : "UNORM_IN_PLACE", "1" },
			{ nullptr, nullptr }
		};
		if (FAILED(D3DCompile(source, sizeof(source) - 1, nullptr, menuOverlayUAV ? macros : nullptr, nullptr, "main", "cs_5_0",
				D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, shader.put(), nullptr)) ||
			FAILED(d3d11Device->CreateComputeShader(shader->GetBufferPointer(), shader->GetBufferSize(), nullptr, menuCompositeShader.put()))) {
			return false;
		}
	}
	if (!nativeUISampler) {
		D3D11_SAMPLER_DESC sampler{};
		sampler.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
		sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
		sampler.MaxLOD = D3D11_FLOAT32_MAX;
		if (FAILED(d3d11Device->CreateSamplerState(&sampler, nativeUISampler.put()))) { return false; }
	}
	if (!QueueD3D11ReuseWait(presentOverrideProducerFence, "Interop.MenuSceneWait")) { return false; }

	FrameTiming::Gpu11Scope timing("UI.MenuResolve");
	if (!menuComputeState) {
		const auto level = d3d11Device->GetFeatureLevel();
		if (FAILED(d3d11Device->CreateDeviceContextState(0, &level, 1, D3D11_SDK_VERSION,
			__uuidof(ID3D11Device), nullptr, menuComputeState.put()))) { return false; }
	}
	// The UI texture may also be bound by an engine shader in another stage.
	winrt::com_ptr<ID3DDeviceContextState> previous;
	d3d11Context->SwapDeviceContextState(menuComputeState.get(), previous.put());
	ID3D11ShaderResourceView* inputs[]{ presentOverrideSharedColor.get(), menuOverlayView.get() };
	auto* output = menuOverlayUAV ? menuOverlayUAV.get() : menuComposite11->uav.get();
	auto* sampler = nativeUISampler.get();
	d3d11Context->CSSetShader(menuCompositeShader.get(), nullptr, 0);
	d3d11Context->CSSetShaderResources(0, 2, inputs);
	d3d11Context->CSSetUnorderedAccessViews(0, 1, &output, nullptr);
	d3d11Context->CSSetSamplers(0, 1, &sampler);
	{
		FrameTiming::Gpu11Scope dispatch("UI.MenuResolve.Blend");
		d3d11Context->Dispatch((desc.Width + 7) / 8, (desc.Height + 7) / 8, 1);
	}
	ID3D11ShaderResourceView* nullInputs[2]{};
	d3d11Context->CSSetShaderResources(0, 2, nullInputs);
	output = nullptr;
	d3d11Context->CSSetUnorderedAccessViews(0, 1, &output, nullptr);
	if (!menuOverlayUAV) {
		FrameTiming::Gpu11Scope copy("UI.MenuResolve.CopyBack");
		d3d11Context->CopyResource(a_uiTarget, menuComposite11->resource.get());
	}

	d3d11Context->SwapDeviceContextState(previous.get(), nullptr);
	return true;
}

void DX12SwapChain::ResolveNativeUIForMenu(const char* marker)
{
	if (!IsReady() || deviceLost || IsWindowUnavailable() || sceneResizeActive ||
		nativeUIIncludesScene || !presentOverrideFinalColor) { return; }
	// Keep the same overlay allocation for Scaleform and ENB caches.
	auto* uiTarget = nativeUIActive && nativeUITexture ? nativeUITexture->resource.get() :
		swapChainBufferProxy ? swapChainBufferProxy->resource.get() : nullptr;
	if (!uiTarget) { return; }
	FrameTiming::CpuScope timing("UI.MenuResolve");
	FrameTiming::CpuScope caller(marker);
	// The D3D11 compositor switches to an isolated context state for the
	// dispatch and copy. That switch also preserves the engine's OM bindings.
	if (ResolveNativeUIOnD3D11(uiTarget)) {
		nativeUIIncludesScene = true;
		return;
	}
	if (deviceLost) { return; }
	struct RestoreTargets
	{
		ID3D11DeviceContext* context;
		std::array<ID3D11RenderTargetView*, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> views{};
		std::array<winrt::com_ptr<ID3D11RenderTargetView>, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> retained;
		winrt::com_ptr<ID3D11DepthStencilView> depth;
		explicit RestoreTargets(ID3D11DeviceContext* a_context) : context(a_context)
		{
			context->OMGetRenderTargets(static_cast<UINT>(views.size()), views.data(), depth.put());
			for (size_t i = 0; i < views.size(); ++i) {
				retained[i].attach(views[i]);
			}
			context->OMSetRenderTargets(0, nullptr, nullptr);
		}
		~RestoreTargets()
		{
			context->OMSetRenderTargets(static_cast<UINT>(views.size()), views.data(), depth.get());
		}
	} restore(d3d11Context.get());
	// Resolve a complete frame before destination-dependent HUDGlass menus,
	// menu background filters or ScopeMenu's black surround. Normal gameplay
	// keeps the split UI path. nativeUIIncludesScene deduplicates every caller.
	if (!menuComposite) {
		D3D11_TEXTURE2D_DESC desc{};
		uiTarget->GetDesc(&desc);
		desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
		menuComposite = std::make_unique<D3D11D3D12SharedTexture>(desc, d3d11Device.get(), d3d12Device.get());
	}
	if (!menuStaging) {
		D3D11_TEXTURE2D_DESC desc{};
		uiTarget->GetDesc(&desc);
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
		menuStaging = std::make_unique<D3D11D3D12SharedTexture>(desc, d3d11Device.get(), d3d12Device.get());
	}
	auto& command = AcquireCommandContext();
	// Only this D3D11 write needs to wait for the previous snapshot's reader.
	// Queue the dependency so the renderer can keep recording the frame.
	if (!QueueD3D11ReuseWait(menuStagingFenceValue, "Interop.MenuStagingWait")) { return; }
	auto* staging = menuStaging.get();
	if (!staging) { return; }
	d3d11Context->CopyResource(staging->resource11.get(), uiTarget);
	const auto inputFence = fenceValue++;
	{
		FrameTiming::CpuScope publish("Interop.MenuInputPublish");
		DX::ThrowIfFailed(SignalD3D11(inputFence));
		// Publish the UI copy before the D3D12 consumer waits on it.
		d3d11Context->Flush();
		DX::ThrowIfFailed(commandQueue->Wait(d3d12Fence.get(), inputFence));
	}
	command.retainedPresentOverride = presentOverrideFinalColor;
	command.timing.Begin(d3d12Device.get(), command.list.get(), "UI.MenuResolve");
	auto* scene = command.retainedPresentOverride.get();
	auto* output = menuComposite->resource12.get();
	auto* input = staging->resource12.get();
	D3D12_RESOURCE_BARRIER before[]{
		CD3DX12_RESOURCE_BARRIER::Transition(scene, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
		CD3DX12_RESOURCE_BARRIER::Transition(input, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
		CD3DX12_RESOURCE_BARRIER::Transition(output, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET)
	};
	command.list->ResourceBarrier(static_cast<UINT>(std::size(before)), before);
	const bool rendered = D3D12UIComposite::GetSingleton()->Render(d3d12Device.get(), command.list.get(), output, scene, input,
		swapChainDesc.Format, swapChainDesc.Width, swapChainDesc.Height,
		command.index, static_cast<uint32_t>(std::size(commandContexts)));
	for (auto& barrier : before) {
		std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
	}
	command.list->ResourceBarrier(static_cast<UINT>(std::size(before)), before);
	command.timing.End(command.list.get());
	ExecuteCommandContext(command);
	menuStagingFenceValue = command.fenceValue;
	if (!rendered) { return; }
	{
		FrameTiming::Gpu11Scope gpu("Interop.MenuCompositeWait");
		DX::ThrowIfFailed(WaitOnD3D11(command.fenceValue));
	}
	d3d11Context->CopyResource(uiTarget, menuComposite->resource11.get());
	nativeUIIncludesScene = true;
}

bool DX12SwapChain::BeginNativeUI()
{
	if (!ENBRenderDomain::Get().Active() || nativeUIActive) {
		return true;
	}
	if (!IsReady() || !swapChainBufferProxyENB) {
		return false;
	}
	// When ENB renders directly at display resolution with every temporal
	// feature off, RT0 and the window target already are the native UI target.
	// Keep that allocation bound and avoid a second full-size D3D11 copy.
	const auto* upscaling = Upscaling::GetSingleton();
	const auto* streamline = Streamline::GetSingleton();
	auto* scene = swapChainBufferProxyENB->resource11.get();
	const auto* sceneRenderer = RE::BSGraphics::GetRendererData();
	D3D11_TEXTURE2D_DESC sceneDesc{};
	scene->GetDesc(&sceneDesc);
	const auto isSceneTarget = [scene](const auto& target) {
		if (target.texture) {
			return reinterpret_cast<ID3D11Texture2D*>(target.texture) == scene;
		}
		// Renderer::Begin can publish only the swapchain views in RT0.
		auto* view = reinterpret_cast<ID3D11RenderTargetView*>(target.rtView);
		if (!view) return false;
		winrt::com_ptr<ID3D11Resource> resource;
		view->GetResource(resource.put());
		return resource.get() == static_cast<ID3D11Resource*>(scene);
	};
	const bool usePassthrough =
		upscaling->settings.upscaleMethodPreference == static_cast<uint>(Upscaling::UpscaleMethod::kDisabled) &&
		upscaling->settings.dlssNREnabled == 0 &&
		upscaling->settings.frameGenerationMode == 0 && !upscaling->settings.dynamicMFGEnabled &&
		!upscaling->IsFrameGenerationActive() && !upscaling->IsExternalFrameGenerationActive() &&
		!streamline->dlssgActive && !FidelityFX::GetSingleton()->IsFrameGenerationEnabled() &&
		!XeSS::GetSingleton()->FGEnabled() && !presentOverrideFinalColor &&
		sceneDesc.Width == swapChainDesc.Width && sceneDesc.Height == swapChainDesc.Height &&
		sceneDesc.Format == swapChainDesc.Format &&
		isSceneTarget(sceneRenderer->renderTargets[0]) &&
		isSceneTarget(sceneRenderer->renderWindow[0].swapChainRenderTarget);
	if (usePassthrough != nativeUIPassthrough) {
		nativeUIPassthrough = usePassthrough;
		++nativeUIGeneration;
		logger::info("[ENB UI] Native scene passthrough {}; generation={}", usePassthrough ? "enabled" : "disabled", nativeUIGeneration);
	}
	if (usePassthrough) {
		return true;
	}
	FrameTiming::CpuScope cpu("UI.ENBNativeResolve");
	FrameTiming::Gpu11Scope gpu("UI.ENBNativeResolve");
	try {
		if (!nativeUITexture) {
			D3D11_TEXTURE2D_DESC desc{};
			swapChainBufferProxyENB->resource11->GetDesc(&desc);
			desc.Width = swapChainDesc.Width;
			desc.Height = swapChainDesc.Height;
			desc.MiscFlags = 0;
			desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
			winrt::com_ptr<ID3D11Texture2D> texture;
			DX::ThrowIfFailed(d3d11Device->CreateTexture2D(&desc, nullptr, texture.put()));
			auto ui = std::make_unique<Texture2D>(texture.detach());
			DX::ThrowIfFailed(d3d11Device->CreateRenderTargetView(ui->resource.get(), nullptr, ui->rtv.put()));
			DX::ThrowIfFailed(d3d11Device->CreateShaderResourceView(ui->resource.get(), nullptr, ui->srv.put()));
			DX::ThrowIfFailed(d3d11Device->CreateUnorderedAccessView(ui->resource.get(), nullptr, ui->uav.put()));
			nativeUITexture = std::move(ui);
			++nativeUIGeneration;
			logger::info("[ENB UI] Native screen-space target {}x{}; scene {}x{}, generation={}",
				desc.Width, desc.Height, ENBRenderDomain::Get().Width(), ENBRenderDomain::Get().Height(), nativeUIGeneration);
		}
		if (!sceneUISRV) {
			DX::ThrowIfFailed(d3d11Device->CreateShaderResourceView(swapChainBufferProxyENB->resource11.get(), nullptr, sceneUISRV.put()));
		}
		if (!nativeUIResolve) {
			constexpr char source[] = R"(
Texture2D<float4> Input : register(t0);
RWTexture2D<float4> Output : register(u0);
SamplerState LinearClamp : register(s0);
[numthreads(8, 8, 1)]
void main(uint3 p : SV_DispatchThreadID)
{
	uint width, height;
	Output.GetDimensions(width, height);
	if (p.x >= width || p.y >= height) return;
	Output[p.xy] = Input.SampleLevel(LinearClamp, (float2(p.xy) + 0.5) / float2(width, height), 0);
})";
			winrt::com_ptr<ID3DBlob> shader, errors;
			DX::ThrowIfFailed(D3DCompile(source, sizeof(source) - 1, nullptr, nullptr, nullptr, "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, shader.put(), errors.put()));
			DX::ThrowIfFailed(d3d11Device->CreateComputeShader(shader->GetBufferPointer(), shader->GetBufferSize(), nullptr, nativeUIResolve.put()));
		}
		if (!nativeUISampler) {
			D3D11_SAMPLER_DESC sampler{};
			sampler.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
			sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
			sampler.MaxLOD = D3D11_FLOAT32_MAX;
			DX::ThrowIfFailed(d3d11Device->CreateSamplerState(&sampler, nativeUISampler.put()));
		}
		// Keep the UI allocation stable for Scaleform/ENB caches. D3D12 reads
		// a fenced swapchain-slot snapshot at Present, so the next UI write does
		// not need to wait for the previous frame's D3D12 composition.
		// A separate D3D12 scene requires a transparent overlay, including when
		// menu rendering leaves an old world image in the D3D11 backbuffer.
		if (presentOverrideFinalColor) {
			const float transparent[4]{};
			d3d11Context->ClearRenderTargetView(nativeUITexture->rtv.get(), transparent);
		} else if (ENBRenderDomain::Get().Width() == swapChainDesc.Width &&
			ENBRenderDomain::Get().Height() == swapChainDesc.Height) {
			// Native-size fallback already contains the world. Preserve it for
			// engine UI, menu background filters and same-frame screenshots.
			d3d11Context->OMSetRenderTargets(0, nullptr, nullptr);
			d3d11Context->CopyResource(nativeUITexture->resource.get(), swapChainBufferProxyENB->resource11.get());
		} else {
			// No separate scene exists in the fallback path: retain its background.
			winrt::com_ptr<ID3D11ComputeShader> oldShader;
			std::array<ID3D11ClassInstance*, 256> instances{};
			UINT instanceCount = static_cast<UINT>(instances.size());
			d3d11Context->CSGetShader(oldShader.put(), instances.data(), &instanceCount);
			winrt::com_ptr<ID3D11ShaderResourceView> oldSRV;
			winrt::com_ptr<ID3D11UnorderedAccessView> oldUAV;
			winrt::com_ptr<ID3D11SamplerState> oldSampler;
			d3d11Context->CSGetShaderResources(0, 1, oldSRV.put());
			d3d11Context->CSGetUnorderedAccessViews(0, 1, oldUAV.put());
			d3d11Context->CSGetSamplers(0, 1, oldSampler.put());
			d3d11Context->OMSetRenderTargets(0, nullptr, nullptr);
			auto* input = sceneUISRV.get();
			auto* output = nativeUITexture->uav.get();
			auto* sampler = nativeUISampler.get();
			d3d11Context->CSSetShader(nativeUIResolve.get(), nullptr, 0);
			d3d11Context->CSSetShaderResources(0, 1, &input);
			d3d11Context->CSSetUnorderedAccessViews(0, 1, &output, nullptr);
			d3d11Context->CSSetSamplers(0, 1, &sampler);
			d3d11Context->Dispatch((swapChainDesc.Width + 7) / 8, (swapChainDesc.Height + 7) / 8, 1);
			input = nullptr;
			output = nullptr;
			d3d11Context->CSSetShaderResources(0, 1, &input);
			d3d11Context->CSSetUnorderedAccessViews(0, 1, &output, nullptr);
			input = oldSRV.get();
			output = oldUAV.get();
			sampler = oldSampler.get();
			d3d11Context->CSSetShaderResources(0, 1, &input);
			d3d11Context->CSSetUnorderedAccessViews(0, 1, &output, nullptr);
			d3d11Context->CSSetSamplers(0, 1, &sampler);
			d3d11Context->CSSetShader(oldShader.get(), instances.data(), instanceCount);
			for (UINT i = 0; i < instanceCount; ++i) {
				instances[i]->Release();
			}
		}
		auto* renderer = RE::BSGraphics::GetRendererData();
		savedSceneTarget = renderer->renderTargets[0];
		auto& target = renderer->renderTargets[0];
		target = {};
		target.texture = reinterpret_cast<REX::W32::ID3D11Texture2D*>(nativeUITexture->resource.get());
		target.rtView = reinterpret_cast<REX::W32::ID3D11RenderTargetView*>(nativeUITexture->rtv.get());
		target.srView = reinterpret_cast<REX::W32::ID3D11ShaderResourceView*>(nativeUITexture->srv.get());
		target.uaView = reinterpret_cast<REX::W32::ID3D11UnorderedAccessView*>(nativeUITexture->uav.get());
		auto* state = Util::State_GetSingleton();
		state->screenWidth = state->backBufferWidth = swapChainDesc.Width;
		state->screenHeight = state->backBufferHeight = swapChainDesc.Height;
		auto* manager = Util::RenderTargetManager_GetSingleton();
		manager->renderTargetData[0].width = swapChainDesc.Width;
		manager->renderTargetData[0].height = swapChainDesc.Height;
		nativeUIActive = true;
		auto* rtv = nativeUITexture->rtv.get();
		d3d11Context->OMSetRenderTargets(1, &rtv, nullptr);
		using SetViewport = void (*)(RE::BSGraphics::RenderTargetManager*);
		static REL::Relocation<SetViewport> setViewport{ REL::ID{ 158420, 2277192 } };
		setViewport(manager);
		D3D11_VIEWPORT viewport{ 0, 0, static_cast<float>(swapChainDesc.Width), static_cast<float>(swapChainDesc.Height), 0, 1 };
		d3d11Context->RSSetViewports(1, &viewport);
		return true;
	} catch (const std::exception& e) {
		logger::error("[ENB UI] Native UI preparation failed: {}", e.what());
		return false;
	}
}

bool DX12SwapChain::AreDLSSGPresentationHooksLoaded() const
{
	auto* streamline = Streamline::GetSingleton();
	bool loaded = false;
	return streamline->featureDLSSG && streamline->slIsFeatureLoaded &&
		streamline->slIsFeatureLoaded(sl::kFeatureDLSS_G, loaded) == sl::Result::eOk && loaded;
}

bool DX12SwapChain::SetDLSSGPresentationHooks(bool a_enabled)
{
	auto* streamline = Streamline::GetSingleton();
	if (Upscaling::GetSingleton()->GetFGProvider() != Upscaling::FGProvider::DLSSG ||
		!streamline->featureDLSSG) return true;
	if (!streamline->slSetFeatureLoaded) return false;

	bool loaded = !a_enabled;
	if (streamline->slIsFeatureLoaded &&
		streamline->slIsFeatureLoaded(sl::kFeatureDLSS_G, loaded) == sl::Result::eOk &&
		loaded == a_enabled) return !a_enabled || (streamline->slDLSSGGetState && streamline->slDLSSGSetOptions) || streamline->BindDLSSGFunctions();

	const auto result = streamline->slSetFeatureLoaded(sl::kFeatureDLSS_G, a_enabled);
	if (result != sl::Result::eOk) {
		logger::error("[Presentation] DLSS-G hook state {} failed: {}", a_enabled, magic_enum::enum_name(result));
		return false;
	}
	if (a_enabled) return streamline->BindDLSSGFunctions();
	streamline->slDLSSGGetState = nullptr;
	streamline->slDLSSGSetOptions = nullptr;
	return true;
}

bool DX12SwapChain::ReleasePresentationBackend()
{
	for (auto& buffer : swapChainBuffers) buffer = nullptr;
	swapChain = nullptr;
	ConfigureFrameLatency();
	auto* xess = XeSS::GetSingleton();
	if (xess->OwnsSwapChain() && !xess->DestroyFG()) return false;
	auto* fidelityFX = FidelityFX::GetSingleton();
	if (fidelityFX->IsFrameGenerationSwapChainActive()) fidelityFX->DestroyFrameGenerationResources();
	return true;
}

HRESULT DX12SwapChain::CreateNativeSwapChain(IDXGIFactory2* a_factory, const DXGI_SWAP_CHAIN_DESC1& a_desc)
{
	auto desc = a_desc;
	desc.Flags |= DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
	winrt::com_ptr<IDXGISwapChain1> physical;
	if (const auto hr = a_factory->CreateSwapChainForHwnd(d3d11Device.get(), hwnd, &desc, nullptr, nullptr, physical.put()); FAILED(hr)) {
		return hr;
	}
	winrt::com_ptr<IDXGISwapChain4> candidate;
	if (const auto hr = physical->QueryInterface(IID_PPV_ARGS(candidate.put())); FAILED(hr)) return hr;
	DXGI_SWAP_CHAIN_DESC1 actual{};
	if (const auto hr = candidate->GetDesc1(&actual); FAILED(hr)) return hr;
	if (actual.Format != desc.Format || actual.Width != desc.Width || actual.Height != desc.Height) return DXGI_ERROR_UNSUPPORTED;
	if (desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT) {
		const auto hr = candidate->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709);
		if (FAILED(hr)) return hr;
	}
	auto* streamline = Streamline::GetSingleton();
	// DLSS-G's hooks are unloaded before creating this presenter. 1.8.0 kept
	// Streamline's common Present hooks on it for DLSS SR; keep that for the
	// DLSS-G provider (or bStreamlineWrapAllFG) and leave XeSS/FSR unwrapped.
	const bool wrapNative = StreamlineWrapsNonDLSSGPresenters() ||
		Upscaling::GetSingleton()->GetFGProvider() == Upscaling::FGProvider::DLSSG;
	if (!wrapNative) {
		logger::info("[DX12SwapChain] Native presenter is not wrapped by Streamline (provider={}, bStreamlineWrapAllFG=0)",
			Upscaling::GetSingleton()->GetFGProviderName());
	}
	if (wrapNative && streamline->UsesD3D12() && streamline->featureDLSS &&
		!LogStreamlineProxy(streamline, "native-present", candidate.get()) &&
		!UpgradeSwapChainForStreamline(streamline, candidate)) return E_NOINTERFACE;
	swapChainDesc = actual;
	swapChain = std::move(candidate);
	applicationFrameLatencyWaitable = true;
	return S_OK;
}

void DX12SwapChain::UpdatePresentationBackend()
{
	auto* upscaling = Upscaling::GetSingleton();
	const auto& settings = upscaling->settings;
	// Release a failed feature's scratch as soon as its last submission
	// retires. Keep the failure latched until the user toggles Warp off.
	const bool warpOff = !FrameWarp::Selected(settings.reflexMode);
	const bool retireWarp = frameWarpFence && (warpOff || frameWarp.Failed());
	const bool clearWarpError = warpOff && frameWarp.Failed();
	if ((retireWarp || clearWarpError) && commandFence && !deviceLost) {
		const auto done = commandFence->GetCompletedValue();
		if (done != UINT64_MAX && done >= frameWarpFence) {
			frameWarp.ResetAfterIdle(warpOff);
			frameWarpFence = 0;
		}
	}

	const auto wasNative = UsesNativePresentation();
	const auto provider = upscaling->GetFGProvider();
	auto* streamline = Streamline::GetSingleton();
	const auto& domain = ENBRenderDomain::Get();
	const bool changingProvider = upscaling->FGProviderChangePending();
	const bool frameGenerationOff = settings.frameGenerationMode == 0 &&
		!upscaling->ShouldUseFrameGeneration(false);
	// Keeping SR on its producing device avoids a per-frame readback wait on Wine.
	const bool wantsNative = changingProvider || (frameGenerationOff && !(protonFence && settings.upscaleMethodPreference != 0) &&
		(settings.upscaleMethodPreference != 0 || !domain.Active() || domain.Quality() == 0));
	const auto currentDesc = swapChainDesc;
	const bool nativeFormat = currentDesc.Format == DXGI_FORMAT_R8G8B8A8_UNORM ||
		currentDesc.Format == DXGI_FORMAT_B8G8R8A8_UNORM ||
		currentDesc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT;
	const bool targetNative = wantsNative && nativeFormat;
	// A D3D12 presenter that must stay (HDR10 output, ENB scene domain without SR,
	// or a platform that forces it) only needs DLSS-G's Present hooks while DLSS-G
	// may generate frames. With them loaded, SL's pacer keeps calling NVAPI's
	// dynamic-MFG setup every Present even with FG Off.
	const bool dlssgProvider = provider == Upscaling::FGProvider::DLSSG && streamline->featureDLSSG &&
		streamline->UsesD3D12() && streamline->slSetFeatureLoaded;
	const bool targetDLSSGHooks = !targetNative && dlssgProvider && !frameGenerationOff;
	const bool wasDLSSGHooks = !wasNative && dlssgProvider && AreDLSSGPresentationHooksLoaded();
	if (changingProvider && wasNative && IsReady() && !deviceLost && !IsLoadingRecoveryPending()) {
		// The old generator and its pacing hooks have already retired on the
		// native presenter. The next frame may now create the new SDK chain.
		upscaling->ApplyFGProviderPreference(swapChainDesc.Format);
		return;
	}
	const bool hooksChange = !changingProvider && !targetNative && !wasNative && dlssgProvider &&
		targetDLSSGHooks != wasDLSSGHooks;
	if ((targetNative == wasNative && !hooksChange) || !IsReady() || deviceLost || IsWindowUnavailable() ||
		IsLoadingRecoveryPending() || Util::State_GetSingleton()->frameCount < 30 ||
		GetTickCount64() < nextPresentationRetry || RE::BSGraphics::GetRendererData()->requestWindowSizeChange) {
		return;
	}
	if ((targetNative || (wasDLSSGHooks && !targetDLSSGHooks)) &&
		(streamline->NeedsDLSSGPresentSafety() || XeSS::GetSingleton()->FGEnabled() ||
			FidelityFX::GetSingleton()->IsFrameGenerationEnabled())) return;
	if (provider == Upscaling::FGProvider::DLSSG && streamline->featureDLSSG &&
		(!streamline->UsesD3D12() || !streamline->slSetFeatureLoaded)) return;
	if (targetNative == wasNative && !hooksChange) return;

	if (changingPresentation.exchange(true, std::memory_order_acq_rel)) return;
	struct FinishTransition
	{
		std::atomic_bool& changing;
		~FinishTransition() { changing.store(false, std::memory_order_release); }
	} finish{ changingPresentation };
	if (!swapChainProxy->TryDetachBackend()) return;
	struct PublishBackend
	{
		DXGISwapChainProxy& proxy;
		winrt::com_ptr<IDXGISwapChain4>& chain;
		~PublishBackend() { proxy.SetSwapChain(chain.get()); }
	} publish{ *swapChainProxy, swapChain };

	BOOL fullscreen = TRUE;
	winrt::com_ptr<IDXGIFactory2> factory;
	if (FAILED(swapChain->GetFullscreenState(&fullscreen, nullptr)) || fullscreen ||
		FAILED(swapChain->GetParent(IID_PPV_ARGS(factory.put())))) {
		nextPresentationRetry = GetTickCount64() + 1000;
		return;
	}
	FrameTiming::CpuScope timing("Present.BackendTransition");
	const auto start = std::chrono::steady_clock::now();
	if (!WaitForInteropIdle()) {
		nextPresentationRetry = GetTickCount64() + 1000;
		return;
	}
	// DLSS-G may still own references after OFF has taken effect. Drain its
	// input fence while the old swapchain and its completion state still exist.
	if (!targetDLSSGHooks && provider == Upscaling::FGProvider::DLSSG && streamline->slDLSSGGetState) {
		sl::DLSSGState state{};
		if (streamline->slDLSSGGetState(streamline->viewport, state, nullptr) == sl::Result::eOk &&
			state.inputsProcessingCompletionFence && state.lastPresentInputsProcessingCompletionFenceValue) {
			auto* fence = static_cast<ID3D12Fence*>(state.inputsProcessingCompletionFence);
			if (fence->GetCompletedValue() < state.lastPresentInputsProcessingCompletionFenceValue &&
				(FAILED(commandQueue->Wait(fence, state.lastPresentInputsProcessingCompletionFenceValue)) || !WaitForGPUIdle())) {
				nextPresentationRetry = GetTickCount64() + 1000;
				return;
			}
		}
	}

	ReShadeDepth::ResetAfterIdle();
	SetPresentOverride(nullptr);
	for (auto& value : presentSlotFenceValues) value.store(0, std::memory_order_relaxed);
	frameSlotFenceValues.fill(0);
	inputReuseFenceValues.fill(0);
	queuedReuseFenceValues.fill(0);
	inputsUsedAtPresent.fill(false);
	if (!ReleasePresentationBackend()) {
		deviceLost = true;
		return;
	}
	d3d11Context->Flush();

	const auto create = [&](bool native, bool dlssgHooks) -> HRESULT {
		if (!SetDLSSGPresentationHooks(!native && dlssgHooks)) return E_FAIL;
		nativePresentation.store(native, std::memory_order_release);
		if (native) return CreateNativeSwapChain(factory.get(), currentDesc);

		auto desc = originalPresentationDesc;
		desc.BufferDesc.Width = currentDesc.Width;
		desc.BufferDesc.Height = currentDesc.Height;
		desc.BufferDesc.Format = currentDesc.Format;
		try {
			CreateSwapChain(presentationFactory.get(), desc, provider == Upscaling::FGProvider::DLSSG ? streamline : nullptr,
				provider == Upscaling::FGProvider::FSR);
			if (swapChainDesc.Format != currentDesc.Format || swapChainDesc.Width != currentDesc.Width ||
				swapChainDesc.Height != currentDesc.Height) return DXGI_ERROR_UNSUPPORTED;
			return S_OK;
		} catch (const std::exception& error) {
			logger::warn("[Presentation] DX12 swapchain recreation failed: {}", error.what());
			return E_FAIL;
		}
	};

	if (const auto hr = create(targetNative, targetDLSSGHooks); FAILED(hr)) {
		logger::warn("[Presentation] Switching to {} failed (0x{:08X}); restoring previous presenter",
			targetNative ? "D3D11" : (targetDLSSGHooks || !dlssgProvider ? "D3D12" : "D3D12 without DLSS-G hooks"),
			static_cast<uint32_t>(hr));
		nextPresentationRetry = GetTickCount64() + 5000;
		upscaling->activeFGProvider = provider;
		if (!ReleasePresentationBackend() || FAILED(create(wasNative, wasDLSSGHooks || !dlssgProvider))) {
			logger::error("[Presentation] Could not restore the previous presenter");
			deviceLost = true;
			return;
		}
	}
	const auto native = UsesNativePresentation();
	if (native) ConfigureFrameLatency();
	frameIndex = swapChain->GetCurrentBackBufferIndex();
	presentPacing.Reset();
	ResetLatencyTelemetry();
	OSD::GetSingleton()->Reset();
	streamline->RequestTemporalReset();
	const bool dlssgHooksNow = !native && dlssgProvider && AreDLSSGPresentationHooksLoaded();
	logger::info("[Presentation] Switched to {} in {:.2f} ms, game swapchain={} frame={}",
		native ? "D3D11" : (dlssgHooksNow || !dlssgProvider ? "D3D12" : "D3D12 without DLSS-G hooks"),
		std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count(),
		static_cast<void*>(swapChainProxy), Util::State_GetSingleton()->frameCount);
}

void DX12SwapChain::AdvanceLoadingRecovery()
{
	if (!IsLoadingScreen() && (loadingState.load(std::memory_order_acquire) & ~kLoadingSources) == appliedLoadingEpoch.load(std::memory_order_acquire)) {
		const auto remaining = loadingResumeFrames.load(std::memory_order_relaxed);
		if (remaining != 0) {
			loadingResumeFrames.store(remaining - 1, std::memory_order_release);
			if (remaining == 1) {
				logger::info("[Presentation] Loading recovery completed after Present frame={} epoch={}",
					Util::State_GetSingleton()->frameCount, appliedLoadingEpoch.load(std::memory_order_relaxed));
			}
		}
	}
}

HRESULT DX12SwapChain::PresentNative(UINT a_syncInterval, UINT a_flags)
{
	if (IsWindowUnavailable()) {
		presentPacing.Reset();
		return swapChain->Present(0, a_flags & ~DXGI_PRESENT_ALLOW_TEARING);
	}
	if (!BeginNativeUI()) return E_FAIL;
	// The engine-facing target may still contain a transparent overlay on
	// frames without a destination-dependent HUD pass.
	ResolveNativeUIForMenu("UI.ResolveForPresent");
	auto* scene = nativeUIActive && nativeUITexture ? nativeUITexture->resource.get() :
		(swapChainBufferProxyENB ? swapChainBufferProxyENB->resource11.get() : swapChainBufferProxy->resource.get());
	winrt::com_ptr<ID3D11Texture2D> backBuffer;
	if (const auto hr = swapChain->GetBuffer(0, IID_PPV_ARGS(backBuffer.put())); FAILED(hr)) return hr;
	{
		FrameTiming::Gpu11Scope copy("Present.NativeStageCopy");
		d3d11Context->CopyResource(backBuffer.get(), scene);
	}
	OSD::GetSingleton()->RenderNative(d3d11Device.get(), d3d11Context.get(), backBuffer.get());
	backBuffer = nullptr;
	FrameTiming::Finish11();

	auto* upscaling = Upscaling::GetSingleton();
	const auto vsync = upscaling->settings.vsyncMode;
	const auto sync = vsync == 2 ? 1u : vsync == 1 ? 0u : a_syncInterval;
	a_flags = GetPresentFlags(swapChain.get(), a_flags, swapChainDesc.Flags, sync, vsync == 1, false);

	auto* streamline = Streamline::GetSingleton();
	const bool emitMarkers = !IsLoadingRecoveryPending() && streamline->NeedsPresentMarkers() &&
		streamline->HasRenderMarkerForFrame(Util::State_GetSingleton()->frameCount);
	if (emitMarkers) streamline->OnPresentStart();
	const auto result = [&] {
		FrameTiming::CpuScope timing("Present.NativeDXGI");
		return swapChain->Present(sync, a_flags);
	}();
	if (emitMarkers) streamline->OnPresentEnd(result, false);
	if (SUCCEEDED(result)) {
		SetPresentOverride(nullptr);
		const auto presentedSlot = frameIndex;
		frameIndex = swapChain->GetCurrentBackBufferIndex();
		upscaling->AdvanceDeferredResourceReleases();
		if (result == S_OK) {
			streamline->AdvanceReflexRecoveryAfterPresent();
			upscaling->OnNRPresentComplete(presentedSlot);
			AdvanceLoadingRecovery();
		}
	} else if (result == DXGI_ERROR_DEVICE_REMOVED || result == DXGI_ERROR_DEVICE_RESET) {
		deviceLost = true;
	}
	if (result != S_OK && result != DXGI_ERROR_WAS_STILL_DRAWING) presentPacing.Reset();
	return result;
}

HRESULT DX12SwapChain::Present(UINT SyncInterval, UINT Flags)
{
	FrameTiming::CpuScope timing("Present.Total", UINT32_MAX, true);
	// TEST does not consume the staged scene or advance resource retirement.
	if (Flags & DXGI_PRESENT_TEST) {
		return swapChain ? swapChain->Present(SyncInterval, Flags) : DXGI_ERROR_INVALID_CALL;
	}
	if (deviceLost) {
		presentPacing.Reset();
		return DXGI_ERROR_DEVICE_REMOVED;
	}
	if (!IsReady()) {
		presentPacing.Reset();
		return DXGI_ERROR_INVALID_CALL;
	}

	auto streamline = Streamline::GetSingleton();
	auto upscaling = Upscaling::GetSingleton();
	const auto osdEnabled = upscaling->settings.osdMode != 0;
	static bool wasOSDEnabled = false;
	if (!osdEnabled && wasOSDEnabled) {
		OSD::GetSingleton()->Reset();
	}
	wasOSDEnabled = osdEnabled;
	ProcessWindowStateTransition();
	if (UsesNativePresentation()) return PresentNative(SyncInterval, Flags);
	// SetOptions takes effect at the next Present. Apply OFF on this thread
	// before clearing input tags so the first menu frame is not interpolated
	// with missing HUD-less/depth/motion resources.
	if (!upscaling->IsFrameGenerationActive() && streamline->dlssgActive) {
		streamline->RequestDLSSGDisable();
	}
	streamline->ApplyPendingDLSSGDisable();
	if (IsWindowUnavailable()) {
		presentPacing.Reset();
		SetPresentOverride(nullptr);
		const auto presentedFrameIndex = frameIndex;
		if (!XeSS::GetSingleton()->BeforePresent()) return E_FAIL;
		const auto result = swapChain->Present(0, Flags & ~DXGI_PRESENT_ALLOW_TEARING);
		XeSS::GetSingleton()->AfterPresent(result);
		const auto removedReason = d3d12Device ? d3d12Device->GetDeviceRemovedReason() : S_OK;
		if (FAILED(removedReason)) {
			deviceLost = true;
		} else if (!FenceFrameSlotAfterPresent(presentedFrameIndex)) {
			return DXGI_ERROR_DEVICE_REMOVED;
		}
		if (SUCCEEDED(result) && !deviceLost) {
			frameIndex = swapChain->GetCurrentBackBufferIndex();
			upscaling->AdvanceDeferredResourceReleases();
		}
		return result;
	}
	const auto dlssgPresentSafety = streamline->NeedsDLSSGPresentSafety();
	// Keep at most the existing number of swapchain slots in flight. Moving
	// input reuse to the GPU must not create an unbounded CPU submission queue.
	{
		if (!WaitForCommandFence(presentSlotFenceValues[frameIndex].load(std::memory_order_acquire))) {
			return DXGI_ERROR_DEVICE_REMOVED;
		}
	}

	auto& commandContext = AcquireCommandContext();
	auto* commandList = commandContext.list.get();
	auto* staging = presentStaging[frameIndex].get();
	if (!staging) {
		return DXGI_ERROR_INVALID_CALL;
	}

	ID3D11Texture2D* captureSource = nullptr;
	if (ENBRenderDomain::Get().Active()) {
		if (!BeginNativeUI()) {
			return E_FAIL;
		}
		// The Present-slot fence above completed the prior D3D12 read of this
		// snapshot. Copy on D3D11 before signaling this frame's UI-ready fence.
		captureSource = nativeUIActive && nativeUITexture ? nativeUITexture->resource.get() :
			swapChainBufferProxyENB->resource11.get();
	} else if (swapChainBufferProxyENB) {
		captureSource = swapChainBufferProxyENB->resource11.get();
	} else {
		captureSource = swapChainBufferProxy->resource.get();
	}
	{
		FrameTiming::CpuScope cpu("Present.D3D11Publish");
		{
			FrameTiming::Gpu11Scope gpu("Present.StageCopy");
			d3d11Context->CopyResource(staging->resource11.get(), captureSource);
		}
		FrameTiming::Finish11();
		{
			FrameTiming::CpuScope signal("Present.D3D11Signal");
			DX::ThrowIfFailed(SignalD3D11(fenceValue));
		}
		// Publish the complete D3D11 UI batch before the consumer queue waits.
		{
			FrameTiming::CpuScope flush("Present.D3D11Flush");
			d3d11Context->Flush();
		}
	}
	{
		FrameTiming::CpuScope wait("Present.D3D12InputWait");
		DX::ThrowIfFailed(commandQueue->Wait(d3d12Fence.get(), fenceValue));
	}
	++fenceValue;
	commandContext.timing.Begin(d3d12Device.get(), commandList, "Present.BackBuffer");

	const auto presentedFrameIndex = frameIndex;
	bool externalFGReady = upscaling->IsExternalFrameGenerationActive();
	if (upscaling->upscaleMethod == Upscaling::UpscaleMethod::kDisabled) {
		// This submission already waits for the HUD-less guides and the final
		// D3D11 UI. Consume only a capture from this engine frame and slot.
		externalFGReady = externalFGReady &&
			upscaling->externalFrameGenerationInputsReady[presentedFrameIndex] &&
			upscaling->externalFrameGenerationCaptureFrames[presentedFrameIndex] == Util::State_GetSingleton()->frameCount;
		if (externalFGReady && upscaling->GetFGProvider() == Upscaling::FGProvider::XeSS) {
			externalFGReady = XeSS::GetSingleton()->PrepareFG(upscaling->settings.xessGeneratedFrames + 1);
		}
		if (externalFGReady) {
			FrameTiming::CpuScope fgTiming("FG.ExternalPrepare");
			externalFGReady = upscaling->EvaluateExternalFrameGeneration(commandList, presentedFrameIndex);
		}
		upscaling->externalFrameGenerationInputsReady[presentedFrameIndex] = false;
	}
	auto destination = swapChainBuffers[presentedFrameIndex].get();
	// Consume the frame stamp even if this Present could not publish depth.
	// Repeated Presents without world rendering must never recycle old depth.
	upscaling->dlssDepthCaptureFrames[presentedFrameIndex] = 0;
	upscaling->fsrDepthCaptureFrames[presentedFrameIndex] = 0;
	auto copySource = staging->resource12.get();
	commandContext.retainedPresentOverride = std::move(presentOverrideFinalColor);
	// The menu's D3D11 background filter has already consumed the resolved scene.
	// Retain its resource through submission, but do not composite it a second time.
	auto overrideFinalColor = nativeUIIncludesScene ? nullptr : commandContext.retainedPresentOverride.get();
	const bool usePresentOverride = overrideFinalColor != nullptr;
	// BeginNativeUI has already resolved the scene to display size when no
	// separate world exists. A second fullscreen resolve would be redundant.
	const bool useComposite = usePresentOverride;

	D3D12_RESOURCE_BARRIER beforeCopy[] = {
		CD3DX12_RESOURCE_BARRIER::Transition(
			copySource,
			D3D12_RESOURCE_STATE_COMMON,
			useComposite ? D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_COPY_SOURCE),
		CD3DX12_RESOURCE_BARRIER::Transition(destination, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST)
	};
	commandList->ResourceBarrier(static_cast<UINT>(std::size(beforeCopy)), beforeCopy);
	D3D12_RESOURCE_STATES destinationState = D3D12_RESOURCE_STATE_COPY_DEST;
	if (useComposite) {
		auto toRenderTarget = CD3DX12_RESOURCE_BARRIER::Transition(destination, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_RENDER_TARGET);
		commandList->ResourceBarrier(1, &toRenderTarget);
		if (overrideFinalColor) {
			auto barrier = CD3DX12_RESOURCE_BARRIER::Transition(overrideFinalColor, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
			commandList->ResourceBarrier(1, &barrier);
		}
		D3D12UIComposite::GetSingleton()->Render(
			d3d12Device.get(),
			commandList,
			destination,
			overrideFinalColor ? overrideFinalColor : copySource,
			usePresentOverride ? copySource : nullptr,
			swapChainDesc.Format,
			swapChainDesc.Width,
			swapChainDesc.Height,
			commandContext.index,
			static_cast<uint32_t>(std::size(commandContexts)));
		if (overrideFinalColor) {
			auto barrier = CD3DX12_RESOURCE_BARRIER::Transition(overrideFinalColor, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
			commandList->ResourceBarrier(1, &barrier);
		}
		destinationState = D3D12_RESOURCE_STATE_RENDER_TARGET;
	} else {
		commandList->CopyResource(destination, copySource);
	}
	auto afterSourceCopy = CD3DX12_RESOURCE_BARRIER::Transition(
		copySource,
		useComposite ? D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_COPY_SOURCE,
		D3D12_RESOURCE_STATE_COMMON);
	commandList->ResourceBarrier(1, &afterSourceCopy);

	if (upscaling->IsFrameGenerationActive() || dlssgPresentSafety) {
		upscaling->TagDLSSGInputs(commandList, presentedFrameIndex);
	}
	auto fidelityFX = FidelityFX::GetSingleton();
	if (fidelityFX->IsFrameGenerationEnabled() && !externalFGReady) {
		const auto desc = destination->GetDesc();
		const auto displaySize = float2(static_cast<float>(desc.Width), static_cast<float>(desc.Height));
		fidelityFX->DisableFrameGeneration(
			d3d12Device.get(),
			commandList,
			swapChain.get(),
			displaySize,
			desc.Format);
	}

	if (osdEnabled) {
		if (destinationState != D3D12_RESOURCE_STATE_RENDER_TARGET) {
			auto beforeOSD = CD3DX12_RESOURCE_BARRIER::Transition(destination, destinationState, D3D12_RESOURCE_STATE_RENDER_TARGET);
			commandList->ResourceBarrier(1, &beforeOSD);
			destinationState = D3D12_RESOURCE_STATE_RENDER_TARGET;
		}
		OSD::GetSingleton()->Render(
			d3d12Device.get(),
			commandList,
			commandContext.osd,
			destination,
			presentedFrameIndex,
			swapChainDesc.Format,
			swapChainDesc.Width,
			swapChainDesc.Height);
		auto afterOSD = CD3DX12_RESOURCE_BARRIER::Transition(destination, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
		commandList->ResourceBarrier(1, &afterOSD);
	} else {
		auto afterCopy = CD3DX12_RESOURCE_BARRIER::Transition(destination, destinationState, D3D12_RESOURCE_STATE_PRESENT);
		commandList->ResourceBarrier(1, &afterCopy);
	}
	commandContext.timing.End(commandList);
	if (osdEnabled) {
		const auto frame = Util::State_GetSingleton()->frameCount;
		// The overlay refreshes twice a second. A sparse GPU clock sample
		// keeps that telemetry off the normal Present path.
		if (IsAppGPULatencySampleFrame(frame)) RecordLatencyTimestamp(commandContext, frame);
	}
	{
		FrameTiming::CpuScope cpu("Present.D3D12Submit");
		ExecuteCommandContext(commandContext, true);
	}
	// A menu may invalidate FG after evaluation. Submit all ONLY_NOW copies
	// before clearing XeFG history, including partially successful tagging.
	if (!externalFGReady && !XeSS::GetSingleton()->DisableFG()) {
		if (!FenceFrameSlotAfterPresent(presentedFrameIndex, &commandContext)) return DXGI_ERROR_DEVICE_REMOVED;
		return E_FAIL;
	}

	const auto vsyncMode = upscaling->settings.vsyncMode;
	UINT presentSyncInterval = vsyncMode == 2 ? 1u : vsyncMode == 1 ? 0u : SyncInterval;
	// FSR propagates SyncInterval to its generated-frame pacing thread.
	if (dlssgPresentSafety) {
		presentSyncInterval = streamline->SupportsDLSSGVSync() ? std::min(presentSyncInterval, 1u) : 0u;
	}
	const UINT presentFlags = GetPresentFlags(swapChain.get(), Flags, swapChainDesc.Flags, presentSyncInterval, vsyncMode == 1, dlssgPresentSafety);
	// Diagnostic only: pacing happens before simulation/input, never here.
	const auto pacingMultiplier = streamline->dlssgActive ? streamline->GetDLSSGPacingMultiplier() :
		(XeSS::GetSingleton()->FGEnabled() ? XeSS::GetSingleton()->PacingMultiplier() : (FidelityFX::GetSingleton()->IsFrameGenerationEnabled() ? 2u : 1u));
	const bool sdkDynamicPacing = streamline->UsesDynamicDLSSGPacing();
	static uint32_t loggedMode = UINT32_MAX, loggedCap = UINT32_MAX, loggedMultiplier = 0, loggedSync = UINT32_MAX;
	static bool loggedDynamicPacing = false;
	if (loggedMode != vsyncMode || loggedCap != upscaling->settings.outputFPSLimit ||
		loggedMultiplier != pacingMultiplier || loggedSync != presentSyncInterval ||
		loggedDynamicPacing != sdkDynamicPacing) {
		logger::info("[Presentation] vsyncMode={} sync={} outputLimit={} multiplier={} applicationLimit={:.2f} sdkDynamic={} (applicationLimit=0 disables the host limiter)",
			vsyncMode, presentSyncInterval, upscaling->settings.outputFPSLimit, pacingMultiplier,
			sdkDynamicPacing ? 0.0 : static_cast<double>(upscaling->settings.outputFPSLimit) / pacingMultiplier,
			sdkDynamicPacing);
		loggedMode = vsyncMode;
		loggedCap = upscaling->settings.outputFPSLimit;
		loggedMultiplier = pacingMultiplier;
		loggedSync = presentSyncInterval;
		loggedDynamicPacing = sdkDynamicPacing;
	}
	const auto emitPresentMarkers = !IsLoadingRecoveryPending() && streamline->NeedsPresentMarkers() &&
		streamline->HasRenderMarkerForFrame(Util::State_GetSingleton()->frameCount);
	const auto depthPresentFrame = static_cast<uint64_t>(Util::State_GetSingleton()->frameCount);
	ReShadeDepth::PublishPresent(presentedFrameIndex, depthPresentFrame, destination);
	if (!XeSS::GetSingleton()->BeforePresent()) {
		if (!FenceFrameSlotAfterPresent(presentedFrameIndex, &commandContext)) return DXGI_ERROR_DEVICE_REMOVED;
		return E_FAIL;
	}
	if (emitPresentMarkers) streamline->OnPresentStart();
	const auto result = [&] {
		FrameTiming::CpuScope cpu("Present.DXGI", UINT32_MAX, true);
		return swapChain->Present(presentSyncInterval, presentFlags);
	}();
	XeSS::GetSingleton()->AfterPresent(result);
	commandContext.latencyPresentSucceeded = result == S_OK;
	if (result == DXGI_ERROR_WAS_STILL_DRAWING && commandContext.retainedPresentOverride) {
		// The engine may retry this logical frame without another world draw.
		// Keep its scene available for the next UI composite.
		presentOverrideFinalColor.copy_from(commandContext.retainedPresentOverride.get());
	}
	if (result != S_OK && result != DXGI_ERROR_WAS_STILL_DRAWING) { presentPacing.Reset(); }
	if (emitPresentMarkers) {
		streamline->OnPresentEnd(result, false);
	}
	if (SUCCEEDED(result)) {
		// Streamline may enqueue work while intercepting Present. Signal after it
		// returns so per-frame shared resources stay alive until that work finishes.
		if (!FenceFrameSlotAfterPresent(presentedFrameIndex, &commandContext)) {
			return DXGI_ERROR_DEVICE_REMOVED;
		}

		upscaling->AdvanceDeferredResourceReleases();
		if (result == S_OK) {
			streamline->OnDLSSGPresentComplete();
			upscaling->OnNRPresentComplete(presentedFrameIndex);
			AdvanceLoadingRecovery();
		}
	}
	if (FAILED(result)) {
		const auto d3d12RemovedReason = d3d12Device ? d3d12Device->GetDeviceRemovedReason() : S_OK;
		HRESULT d3d11RemovedReason = S_OK;
		if (d3d11Device) {
			winrt::com_ptr<ID3D11Device> d3d11Base;
			if (SUCCEEDED(d3d11Device->QueryInterface(IID_PPV_ARGS(d3d11Base.put())))) {
				d3d11RemovedReason = d3d11Base->GetDeviceRemovedReason();
			}
		}

		logger::error(
			"[DX12SwapChain] Present failed result=0x{:08X}({}) d3d12Removed=0x{:08X}({}) d3d11Removed=0x{:08X}({}) sync={} flags=0x{:X} frameIndex={} queue={} swapchain={} thread={}",
			static_cast<uint32_t>(result),
			HResultName(result),
			static_cast<uint32_t>(d3d12RemovedReason),
			HResultName(d3d12RemovedReason),
			static_cast<uint32_t>(d3d11RemovedReason),
			HResultName(d3d11RemovedReason),
			presentSyncInterval,
			presentFlags,
			presentedFrameIndex,
			static_cast<void*>(commandQueue.get()),
			static_cast<void*>(swapChain.get()),
			GetCurrentThreadId());

		if (FAILED(d3d12RemovedReason)) {
			deviceLost = true;
		} else {
			// Present interception can submit work even when DXGI reports a transient
			// mode-change failure. Fence that work before any frame-slot reuse.
			if (FenceFrameSlotAfterPresent(presentedFrameIndex, &commandContext)) {
				if (result != DXGI_ERROR_WAS_STILL_DRAWING) {
					SuspendTemporalFeatures("Present failure");
					windowStateDirty.store(true, std::memory_order_release);
				}
			}
		}
	}
	if (FAILED(result)) {
		return result;
	}

	SetPresentOverride(nullptr);
	const auto nextFrameIndex = swapChain->GetCurrentBackBufferIndex();

	if (dlssgPresentSafety || upscaling->IsFrameGenerationActive()) {
		streamline->QueryDLSSGState();
	}

	static bool loggedPresentAdjustment = false;
	if (dlssgPresentSafety && !loggedPresentAdjustment && (presentSyncInterval != SyncInterval || presentFlags != Flags)) {
		logger::info(
			"[DX12SwapChain] DLSS-G adjusted present sync {}->{} flags 0x{:X}->0x{:X}",
			SyncInterval,
			presentSyncInterval,
			Flags,
			presentFlags);
		loggedPresentAdjustment = true;
	}

	frameIndex = nextFrameIndex;
	return S_OK;
}

bool DX12SwapChain::FrameWarpAvailable() const
{
	const auto* streamline = Streamline::GetSingleton();
	return streamline->frameWarpRuntime && streamline->UsesD3D12() && !frameWarp.Failed();
}

bool DX12SwapChain::FrameWarpActive() const
{
	return FrameWarp::Selected(Upscaling::GetSingleton()->settings.reflexMode) && FrameWarpAvailable() &&
		CanEvaluateD3D12() && !temporalFeaturesSuspended && !IsLoadingRecoveryPending() && !IsWindowUnavailable();
}

std::optional<FrameWarp::Turn> DX12SwapChain::SampleFrameWarp(uint32_t frame)
{
	if (!FrameWarpActive()) return {};
	return FrameWarp::Sample(hwnd, frame);
}

DX12SwapChain::D3D12EvaluationResult DX12SwapChain::EvaluateD3D12WorkForCurrentFrame(bool a_evaluateDLSS, bool a_evaluateFSR,
	bool a_evaluateFSRFrameGeneration, bool a_waitForD3D11Consumption, const FrameWarp::Turn* nativeTurn)
{
	D3D12EvaluationResult result{};
	if (!CanEvaluateD3D12() || temporalFeaturesSuspended || IsWindowUnavailable()) {
		return result;
	}

	if (a_evaluateFSRFrameGeneration && !EnsureExternalFrameGenerationSwapChain()) {
		a_evaluateFSRFrameGeneration = false;
	}

	if (!a_evaluateDLSS && !a_evaluateFSR && !a_evaluateFSRFrameGeneration && !nativeTurn) {
		return result;
	}

	auto* upscaling = Upscaling::GetSingleton();
	auto* streamline = Streamline::GetSingleton();
	// Pump input before taking a slot or opening a command list. A window
	// message may cause the game to re-enter the renderer or change size.
	const auto frame = Util::State_GetSingleton()->frameCount;
	const auto late = (a_evaluateDLSS || a_evaluateFSR) ? SampleFrameWarp(frame) : std::nullopt;
	const auto* turn = late ? &*late : nativeTurn;
	if (!CanEvaluateD3D12() || IsWindowUnavailable() || frame != Util::State_GetSingleton()->frameCount) return result;
	if (a_evaluateFSR && !Upscaling::GetSingleton()->PrepareD3D12TemporalSR(frameIndex)) return result;
	if (a_evaluateFSRFrameGeneration && upscaling->GetFGProvider() == Upscaling::FGProvider::XeSS &&
		!XeSS::GetSingleton()->PrepareFG(upscaling->settings.xessGeneratedFrames + 1)) {
		a_evaluateFSRFrameGeneration = false;
		if (!a_evaluateDLSS && !a_evaluateFSR) return result;
	}
	const auto evaluationFrameIndex = frameIndex;
	nvngx::dlss_nr::D3D12EvaluationParameters nrPreparation{};
	if ((a_evaluateDLSS || a_evaluateFSR) && streamline->GetD3D12DLSSNRPreparation(evaluationFrameIndex, nrPreparation)) {
		// Lifecycle work precedes this frame's input-ready queue wait. Flush
		// D3D11 explicitly before the exceptional CPU drain, then submit NGX
		// creation separately from NR/SR evaluation. Normal frames never drain.
		if (!WaitForInteropIdle()) {
			return result;
		}
		// Both queues are drained: release unused D3D11 driver caches before
		// allocating NR's larger working set. This does not pin NR memory.
		if (d3d11Device) {
			winrt::com_ptr<IDXGIDevice3> trimDevice;
			if (SUCCEEDED(d3d11Device->QueryInterface(IID_PPV_ARGS(trimDevice.put())))) {
				trimDevice->Trim();
			}
		}
		auto& initialization = AcquireCommandContext();
		const auto prepared = streamline->PrepareD3D12DLSSNR(initialization.list.get(), nrPreparation);
		// Even an unsuccessful NGX creation may record GPU work. Submit and
		// fence it rather than resetting/releasing an apparently idle context.
		ExecuteCommandContext(initialization);
		// Feature creation itself changes the NR working set. Present one
		// SR-only frame after that submission before evaluating the new feature.
		Upscaling::GetSingleton()->DeferNRUntilPresent(false);
		logger::info("[DLSS-NR Direct] Preparation submitted ready={} input={}x{} mode={} passes={} fence={}",
			prepared, nrPreparation.inputWidth, nrPreparation.inputHeight,
			nrPreparation.options.performanceMode, nrPreparation.passCount, initialization.fenceValue);
	}
	// Acquire before queueing this frame's consumer wait. Reuse/lifecycle work
	// must not leave a fresh queue dependency ahead of an unsubmitted list.
	auto& commandContext = AcquireCommandContext();
	auto* commandList = commandContext.list.get();
	{
		FrameTiming::CpuScope publish("Interop.EvaluationInputPublish");
		{
			FrameTiming::CpuScope signal("Interop.D3D11InputSignal");
			DX::ThrowIfFailed(SignalD3D11(fenceValue));
		}
		// Publish scene/guide copies independently of subsequent UI rendering.
		{
			FrameTiming::CpuScope flush("Interop.D3D11InputFlush");
			d3d11Context->Flush();
		}
		{
			FrameTiming::CpuScope wait("Interop.D3D12InputWait");
			DX::ThrowIfFailed(commandQueue->Wait(d3d12Fence.get(), fenceValue));
		}
		++fenceValue;
	}

	// The raw ReShade depth snapshot is recorded on D3D11 before this submission;
	// ReShade itself runs automatically on the final D3D12 swapchain at Present.

	{
		FrameTiming::CpuScope cpu("Upscaling.D3D12Evaluate");
		commandContext.timing.Begin(d3d12Device.get(), commandList, "Upscaling.D3D12Evaluate");
		const auto slot = evaluationFrameIndex;
		if (a_evaluateFSR) result.fsr = upscaling->EvaluateD3D12FSR(commandList, slot);
		if (a_evaluateDLSS) result.dlss = upscaling->EvaluateD3D12DLSS(commandList, slot);
		const bool succeeded = (!a_evaluateFSR || result.fsr) && (!a_evaluateDLSS || result.dlss);
		if (turn && succeeded) {
			// Use the actual final SR/NR color. Never select a leftover guide
			// by size alone after a hot switch between providers.
			const auto stamp = result.fsr ? upscaling->fsrDepthCaptureFrames[slot] : upscaling->dlssDepthCaptureFrames[slot];
			if (stamp == static_cast<uint64_t>(frame) + 1) {
				auto* scene = result.fsr ? upscaling->fsrOutputD3D12[slot].get() :
					result.dlss && upscaling->dlssD3D12Sharpened[slot] ? upscaling->dlssSharpenedD3D12[slot].get() : upscaling->dlssgHUDLessD3D12[slot].get();
				auto* depth = result.fsr ? upscaling->fsrDepthD3D12[slot].get() :
					result.dlss ? upscaling->dlssDepthD3D12[slot].get() : upscaling->dlssgDepthD3D12[slot].get();
				FrameTiming::Gpu12Scope gpu(commandList, "Reflex2.FrameWarp");
				result.warped = frameWarp.Evaluate(d3d12Device.get(), commandList, commandContext.warp, scene, depth, *turn,
					upscaling->GetFrameWarpAlpha(slot, frame));
			}
		}
		// Both external FG and DLSS-G's later tags see the same HUD-less
		// image that the game will compose, including on warp failure.
		if (a_evaluateFSRFrameGeneration && succeeded)
			result.externalFrameGeneration = upscaling->EvaluateExternalFrameGeneration(commandList, slot);
		commandContext.timing.End(commandList);
	}

	// An unsuccessful SDK call may already have recorded copies/dispatches.
	// Submit and retire this list even on failure before shared inputs are reused.
	ExecuteCommandContext(commandContext);
	const auto signalValue = commandContext.fenceValue;
	if (turn) frameWarpFence = signalValue;
	frameSlotFenceValues[evaluationFrameIndex] = signalValue;
	inputReuseFenceValues[evaluationFrameIndex] = signalValue;
	inputsUsedAtPresent[evaluationFrameIndex] = upscaling->IsFrameGenerationActive() ||
		upscaling->IsExternalFrameGenerationActive() || Streamline::GetSingleton()->NeedsDLSSGPresentSafety();

	if (a_waitForD3D11Consumption) {
		FrameTiming::CpuScope wait("Interop.D3D11ResultWait");
		FrameTiming::Gpu11Scope gpu("Interop.D3D11ResultWait");
		DX::ThrowIfFailed(WaitOnD3D11(signalValue));
	}
	return result;
}

bool DX12SwapChain::EvaluateD3D12DLSSForCurrentFrame()
{
	return EvaluateD3D12WorkForCurrentFrame(true, false, false).dlss;
}

bool DX12SwapChain::EvaluateD3D12FSRForCurrentFrame()
{
	return EvaluateD3D12WorkForCurrentFrame(false, true, false).fsr;
}

void DX12SwapChain::SetPresentOverride(ID3D12Resource* a_finalColor, Texture2D* a_sharedColor, bool a_evaluated)
{
	presentOverrideFinalColor.copy_from(a_finalColor);
	presentOverrideSharedColor = nullptr;
	presentOverrideProducerFence = 0;
	if (!a_finalColor || !a_sharedColor) { return; }
	if (!a_sharedColor->srv && FAILED(d3d11Device->CreateShaderResourceView(
			a_sharedColor->resource.get(), nullptr, a_sharedColor->srv.put()))) { return; }
	presentOverrideSharedColor = a_sharedColor->srv;
	presentOverrideProducerFence = a_evaluated ? inputReuseFenceValues[frameIndex] : 0;
}

bool DX12SwapChain::EnsureExternalFrameGenerationSwapChain()
{
	if (!CanUseD3D12FrameGeneration()) return false;
	if (Upscaling::GetSingleton()->GetFGProvider() == Upscaling::FGProvider::XeSS) return XeSS::GetSingleton()->OwnsSwapChain();
	if (!fidelityFXFrameGenerationSwapChainAllowed) {
		return false;
	}

	auto* fidelityFX = FidelityFX::GetSingleton();
	if (fidelityFX->IsFrameGenerationSwapChainActive()) {
		return true;
	}

	auto* originalSwapChain = swapChain.get();
	if (!originalSwapChain) {
		return false;
	}

	if (!WaitForGPUIdle()) {
		return false;
	}

	originalSwapChain->AddRef();
	IDXGISwapChain4* wrappedSwapChain = originalSwapChain;
	const auto created = fidelityFX->CreateFrameGenerationSwapChain(&wrappedSwapChain, commandQueue.get());
	if (created && wrappedSwapChain) {
		if (wrappedSwapChain != originalSwapChain) {
			winrt::com_ptr<IDXGISwapChain4> wrappedOwner;
			wrappedOwner.attach(wrappedSwapChain);
			EnableStreamlinePresentForExternalFG(wrappedOwner);
			swapChain = wrappedOwner;
			ConfigureFrameLatency();
			if (swapChainProxy) {
				swapChainProxy->SetSwapChain(swapChain.get());
			}
			RefreshBackBuffers();
			frameIndex = swapChain->GetCurrentBackBufferIndex();
		}

		originalSwapChain->Release();
		logger::info("[DX12SwapChain] FidelityFX frame generation swapchain enabled at runtime");
		return true;
	}

	if (wrappedSwapChain && wrappedSwapChain != originalSwapChain) {
		wrappedSwapChain->Release();
	}
	originalSwapChain->Release();
	logger::warn("[DX12SwapChain] FidelityFX frame generation swapchain could not be enabled");
	return false;
}

HRESULT DX12SwapChain::GetDevice(REFIID a_riid, void** a_device)
{
	if (!a_device) {
		return E_POINTER;
	}

	if (a_riid == __uuidof(ID3D11Device) ||
		a_riid == __uuidof(ID3D11Device1) ||
		a_riid == __uuidof(ID3D11Device2) ||
		a_riid == __uuidof(ID3D11Device3) ||
		a_riid == __uuidof(ID3D11Device4) ||
		a_riid == __uuidof(ID3D11Device5)) {
		return d3d11Device->QueryInterface(a_riid, a_device);
	}

	return swapChain->GetDevice(a_riid, a_device);
}

void DX12SwapChain::RefreshBackBuffers()
{
	if (UsesNativePresentation()) {
		Upscaling::GetSingleton()->UpdateTextureMemoryUpgradeReserve();
		return;
	}
	if (commandFence && !WaitForGPUIdle()) {
		DX::ThrowIfFailed(DXGI_ERROR_DEVICE_REMOVED);
	}
	for (auto& backBuffer : swapChainBuffers) {
		backBuffer = nullptr;
	}

	for (auto i = 0; i < std::size(swapChainBuffers); ++i) {
		DX::ThrowIfFailed(swapChain->GetBuffer(i, IID_PPV_ARGS(swapChainBuffers[i].put())));
	}
	Upscaling::GetSingleton()->UpdateTextureMemoryUpgradeReserve();
}
